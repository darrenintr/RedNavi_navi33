// SPDX-License-Identifier: BSD-3-Clause
// A texture nobody has written reads as zeros. The storage behind a new image is a slice of a slab or a pooled
// allocation that an earlier texture used, so the first use has to clear it: without that, a texture whose first
// write is a copy into one level, one slice or one rectangle shows the earlier texture everywhere else.
// Runs without a GPU or a Vulkan loader: the commands are recorded by the functions below.
#include "../../RedNaviMTL/rn_vk.c"
#include <assert.h>

static unsigned failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

#define TEST_LEVELS 16u
#define TEST_LAYERS 8u

static VkImageLayout trackedLayout;                  // where the recorded barriers have left the image
static unsigned sequence;                            // order of the recorded commands
static unsigned clears, clearSequence;
static VkImageSubresourceRange clearRange;
static unsigned zeroCalls, zeroRegions, zeroSequence, recordErrors;
static uint64_t coveredRows[TEST_LEVELS][TEST_LAYERS];   // rows of blocks zeroed, by level and layer
static unsigned callerCopies, callerCopySequence;
static VkBufferImageCopy callerRegion;

static const VkBuffer ZERO_BUFFER = (VkBuffer)(uintptr_t)0x5000;
static unsigned blockDim, blockBytes;

static void rec_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst, VkDependencyFlags flags,
    uint32_t nm, const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni, const VkImageMemoryBarrier *im) {
    (void)cb; (void)src; (void)dst; (void)flags; (void)nm; (void)m; (void)nb; (void)b;
    for (uint32_t i = 0; i < ni; i++) {
        if (im[i].oldLayout != VK_IMAGE_LAYOUT_UNDEFINED && im[i].oldLayout != trackedLayout) recordErrors++;
        trackedLayout = im[i].newLayout;
    }
}

static void rec_clear(VkCommandBuffer cb, VkImage image, VkImageLayout layout, const VkClearColorValue *color,
    uint32_t count, const VkImageSubresourceRange *ranges) {
    (void)cb; (void)image;
    static const VkClearColorValue zero;
    if (layout != trackedLayout || layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL || count != 1 ||
        memcmp(color, &zero, sizeof(zero))) recordErrors++;
    clearRange = ranges[0];
    clears++;
    clearSequence = ++sequence;
}

static void rec_copy(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout layout, uint32_t count,
    const VkBufferImageCopy *regions) {
    (void)cb; (void)dst;
    if (layout != trackedLayout || layout != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) recordErrors++;
    if (src != ZERO_BUFFER) {                        // a copy the caller asked for
        callerCopies++;
        callerCopySequence = ++sequence;
        callerRegion = regions[0];
        return;
    }
    zeroCalls++;
    zeroSequence = ++sequence;
    if (count > RN_VK_ZERO_FILL_REGIONS) recordErrors++;
    for (uint32_t i = 0; i < count; i++) {
        const VkBufferImageCopy *r = &regions[i];
        const uint32_t level = r->imageSubresource.mipLevel, layer = r->imageSubresource.baseArrayLayer;
        if (level >= TEST_LEVELS || layer >= TEST_LAYERS || r->imageSubresource.layerCount != 1 ||
            r->imageOffset.x != 0 || r->imageExtent.depth != 1 || !blockDim) { recordErrors++; continue; }
        const uint64_t blocksWide = (r->imageExtent.width + blockDim - 1) / blockDim;
        const uint64_t blocksHigh = (r->imageExtent.height + blockDim - 1) / blockDim;
        // The source is one buffer of zeros read from its start: every region has to fit inside it.
        if (r->bufferOffset != 0 || blocksWide * blocksHigh * blockBytes > RN_VK_ZERO_FILL_BYTES) recordErrors++;
        if (r->imageOffset.y % (int32_t)blockDim) recordErrors++;
        coveredRows[level][layer] += blocksHigh;
        zeroRegions++;
    }
}

static rn_vk_buffer zeroBuffer;

static void init_vk(rn_vk *vk) {
    memset(vk, 0, sizeof(*vk));
    vk->dev = (VkDevice)(uintptr_t)0x1;
    vk->CmdPipelineBarrier = rec_barrier;
    vk->CmdClearColorImage = rec_clear;
    vk->CmdCopyBufferToImage = rec_copy;
    // The buffer of zeros is made on first use from a host allocation; here it is handed over ready.
    memset(&zeroBuffer, 0, sizeof(zeroBuffer));
    zeroBuffer.buf = ZERO_BUFFER;
    zeroBuffer.size = RN_VK_ZERO_FILL_BYTES;
    atomic_store(&vk->zeroFill, &zeroBuffer);
    trackedLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    sequence = clears = clearSequence = zeroCalls = zeroRegions = zeroSequence = recordErrors = 0;
    callerCopies = callerCopySequence = 0;
    blockDim = blockBytes = 0;
    memset(&clearRange, 0, sizeof(clearRange));
    memset(coveredRows, 0, sizeof(coveredRows));
}

static rn_vk_image *make_image(int format, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers) {
    rn_vk_image *im = calloc(1, sizeof(*im));
    assert(im);
    im->img = (VkImage)(uintptr_t)0x2000;
    im->view = (VkImageView)(uintptr_t)0x2001;
    im->format = format;
    im->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    im->samples = VK_SAMPLE_COUNT_1_BIT;
    im->w = w; im->h = h; im->d = 1;
    im->levels = levels; im->layers = layers;
    im->texel = rn_vk_format_texel_bytes(format);
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(im->texel);
    return im;
}

static const VkCommandBuffer CB = (VkCommandBuffer)(uintptr_t)0x3000;

// An uncompressed texture that is used before anything wrote it: one clear over every level and layer.
static void test_uncompressed_is_cleared(void) {
    rn_vk vk;
    init_vk(&vk);
    rn_vk_image *im = make_image(RN_VK_RGBA8, 256, 128, 9, 6);
    rn_vk_image *list[1] = {im};
    images_in_ex(&vk, CB, list, 1, 1);
    CHECK(clears == 1, "%u clears, expected 1", clears);
    CHECK(clearRange.baseMipLevel == 0 && clearRange.levelCount == 9 && clearRange.baseArrayLayer == 0 && clearRange.layerCount == 6,
          "the clear covers levels %u+%u, layers %u+%u", clearRange.baseMipLevel, clearRange.levelCount,
          clearRange.baseArrayLayer, clearRange.layerCount);
    CHECK(!zeroCalls, "%u copies of zeros for a format that can be cleared", zeroCalls);
    CHECK(!recordErrors, "%u recording errors", recordErrors);
    CHECK(im->initialized == 1, "the image is not marked initialized");
    CHECK(im->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && trackedLayout == im->layout,
          "the image ends in layout %d (recorded %d)", (int)im->layout, (int)trackedLayout);
    free(im);
}

// A block-compressed texture cannot be cleared: every block row of every level and layer is copied from zeros, and no
// region reads past the end of the buffer of zeros.
static void check_compressed(int format, uint32_t w, uint32_t h, uint32_t levels, uint32_t layers) {
    rn_vk vk;
    init_vk(&vk);
    rn_vk_image *im = make_image(format, w, h, levels, layers);
    blockDim = rn_vk_format_block_dim(format);
    blockBytes = im->texel;
    rn_vk_image *list[1] = {im};
    images_in_ex(&vk, CB, list, 1, 1);
    CHECK(!clears, "%ux%u: %u clears of a block-compressed image", w, h, clears);
    CHECK(zeroCalls > 0, "%ux%u: nothing was copied from the zeros", w, h);
    for (uint32_t level = 0; level < levels; level++) {
        uint32_t mh = h >> level;
        if (!mh) mh = 1;
        const uint64_t want = (mh + blockDim - 1) / blockDim;
        for (uint32_t layer = 0; layer < layers; layer++)
            CHECK(coveredRows[level][layer] == want, "%ux%u level %u layer %u: %llu block rows zeroed, expected %llu",
                  w, h, level, layer, (unsigned long long)coveredRows[level][layer], (unsigned long long)want);
    }
    CHECK(!recordErrors, "%ux%u: %u recording errors", w, h, recordErrors);
    CHECK(im->initialized == 1 && im->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && trackedLayout == im->layout,
          "%ux%u: initialized %d, layout %d (recorded %d)", w, h, im->initialized, (int)im->layout, (int)trackedLayout);
    free(im);
}

static void test_compressed_is_zeroed(void) {
    check_compressed(RN_VK_BC3_RGBA, 512, 512, 10, 6);        // an array of small textures: one region for each level and layer
    check_compressed(RN_VK_BC1_RGBA, 4096, 4096, 13, 1);      // a level larger than the buffer of zeros: bands of rows
    check_compressed(RN_VK_BC7_RGBA, 8192, 8192, 1, 2);
    check_compressed(RN_VK_BC3_RGBA, 130, 70, 8, 1);          // sizes that are not multiples of the block
}

// An image that already has contents is left alone.
static void test_initialized_is_untouched(void) {
    rn_vk vk;
    init_vk(&vk);
    rn_vk_image *im = make_image(RN_VK_RGBA8, 64, 64, 1, 1);
    im->initialized = 1;
    im->layout = trackedLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    rn_vk_image *list[1] = {im};
    images_in_ex(&vk, CB, list, 1, 1);
    CHECK(!clears && !zeroCalls, "%u clears and %u copies on an initialized image", clears, zeroCalls);
    CHECK(im->layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, "the layout changed to %d", (int)im->layout);
    free(im);
}

// Images whose pixels come from somewhere else (an IOSurface, the caller's host memory) or whose first contents are
// the caller's business (a heap placement) are not cleared here.
static void test_other_owners_are_untouched(void) {
    static rn_vk_heap heap;
    for (int kind = 0; kind < 3; kind++) {
        rn_vk vk;
        init_vk(&vk);
        rn_vk_image *im = make_image(RN_VK_BGRA8, 64, 64, 1, 1);
        if (kind == 0) im->surfId = 7;
        else if (kind == 1) im->hostmem = 1;
        else im->heap = &heap;
        rn_vk_image *list[1] = {im};
        images_in_ex(&vk, CB, list, 1, 1);
        CHECK(!clears && !zeroCalls, "kind %d: %u clears and %u copies", kind, clears, zeroCalls);
        CHECK(im->initialized == 1, "kind %d: the image is not marked initialized", kind);
        free(im);
    }
}

// The case Roblox hits: the first write to a new texture is a blit into one level of one slice. The whole image is
// cleared before that copy, and the copy itself still lands where the caller put it.
static void test_partial_copy_clears_first(void) {
    rn_vk vk;
    init_vk(&vk);
    rn_vk_render_batch *batch = calloc(1, sizeof(*batch));
    rn_vk_buffer *src = calloc(1, sizeof(*src));
    assert(batch && src);
    batch->vk = &vk;
    batch->cb = CB;
    src->buf = (VkBuffer)(uintptr_t)0x6000;
    src->size = 32u * 32u * 4u;
    rn_vk_image *im = make_image(RN_VK_RGBA8, 64, 64, 3, 2);
    const int rc = rn_vk_render_batch_copy_buffer_to_image(batch, src, 0, 32u * 4u, 32u * 32u * 4u, im, 1, 1, 0, 0, 0, 32, 32, 1);
    CHECK(rc == 1, "the copy was refused (%d)", rc);
    CHECK(clears == 1 && clearRange.levelCount == 3 && clearRange.layerCount == 2,
          "%u clears over %u levels and %u layers", clears, clearRange.levelCount, clearRange.layerCount);
    CHECK(callerCopies == 1, "%u copies from the caller's buffer", callerCopies);
    CHECK(clearSequence && clearSequence < callerCopySequence, "the clear (#%u) does not come before the copy (#%u)",
          clearSequence, callerCopySequence);
    CHECK(callerRegion.imageSubresource.mipLevel == 1 && callerRegion.imageSubresource.baseArrayLayer == 1 &&
          callerRegion.imageExtent.width == 32 && callerRegion.imageExtent.height == 32,
          "the copy went to level %u layer %u, %ux%u", callerRegion.imageSubresource.mipLevel,
          callerRegion.imageSubresource.baseArrayLayer, callerRegion.imageExtent.width, callerRegion.imageExtent.height);
    CHECK(!recordErrors, "%u recording errors", recordErrors);
    free(batch->changed);
    free(batch);
    free(src);
    free(im);
}

// A render pass lists its attachments among its inputs and clears what it needs itself: preparing the inputs of a
// pass adds no clear of its own (a recycled render target would otherwise be cleared twice on every reuse).
static void test_pass_inputs_add_no_clear(void) {
    rn_vk vk;
    init_vk(&vk);
    rn_vk_image *im = make_image(RN_VK_RGBA8, 64, 64, 1, 1);
    rn_vk_image *list[1] = {im};
    images_in(&vk, CB, list, 1);
    CHECK(!clears && !zeroCalls, "%u clears and %u copies while preparing pass inputs", clears, zeroCalls);
    CHECK(im->initialized == 1, "the image is not marked initialized");
    free(im);
}

// A copy that covers a one-level, one-layer texture leaves nothing unwritten: no clear in front of it.
static void test_whole_copy_adds_no_clear(void) {
    rn_vk vk;
    init_vk(&vk);
    rn_vk_render_batch *batch = calloc(1, sizeof(*batch));
    rn_vk_buffer *src = calloc(1, sizeof(*src));
    assert(batch && src);
    batch->vk = &vk;
    batch->cb = CB;
    src->buf = (VkBuffer)(uintptr_t)0x6000;
    src->size = 64u * 64u * 4u;
    rn_vk_image *im = make_image(RN_VK_RGBA8, 64, 64, 1, 1);
    const int rc = rn_vk_render_batch_copy_buffer_to_image(batch, src, 0, 64u * 4u, 64u * 64u * 4u, im, 0, 0, 0, 0, 0, 64, 64, 1);
    CHECK(rc == 1, "the copy was refused (%d)", rc);
    CHECK(!clears && !zeroCalls && callerCopies == 1, "%u clears, %u copies of zeros, %u copies from the caller",
          clears, zeroCalls, callerCopies);
    CHECK(!recordErrors, "%u recording errors", recordErrors);
    free(batch->changed);
    free(batch);
    free(src);
    free(im);
}

int main(void) {
    test_uncompressed_is_cleared();
    test_compressed_is_zeroed();
    test_initialized_is_untouched();
    test_other_owners_are_untouched();
    test_partial_copy_clears_first();
    test_pass_inputs_add_no_clear();
    test_whole_copy_adds_no_clear();
    if (failures) {
        fprintf(stderr, "metal_uninit_image_zero_test: %u failure(s)\n", failures);
        return 1;
    }
    puts("metal_uninit_image_zero_test: ok");
    return 0;
}
