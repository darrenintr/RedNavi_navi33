// Exercise the descriptor-array write path (fill_writes) without a GPU or a Vulkan loader: a binding whose rn_vk_binding.count
// is N consumes N consecutive rn_vk_arg elements and produces one write of descriptorCount N.
#include "../../RedNaviMTL/rn_vk.c"
#include <assert.h>

int main(void) {
    rn_vk vk = {0};
    vk.storageAlign = 4;

    rn_vk_buffer buf_a = {.buf = (VkBuffer)0xA, .size = 256};
    rn_vk_buffer buf_b = {.buf = (VkBuffer)0xB, .size = 128};
    rn_vk_image img[3] = {{.view = (VkImageView)0x10}, {.view = (VkImageView)0x11}, {.view = (VkImageView)0x12}};
    rn_vk_sampler samp = {.s = (VkSampler)0x20};

    // Four bindings, seven elements: a buffer array of two, a texture array of three, one sampler, one static sampler.
    const unsigned kinds[4] = {RN_VK_BUFFER, RN_VK_SAMPLED_IMAGE, RN_VK_SAMPLER, RN_VK_STATIC_SAMPLER};
    const unsigned binds[4] = {10, 20, 30, 40};
    const unsigned counts[4] = {2, 3, 1, 1};
    VkSampler statics[4] = {NULL, NULL, NULL, (VkSampler)0x99};
    const rn_vk_arg args[7] = {
        {.buffer = &buf_a, .offset = 4}, {.buffer = &buf_b, .offset = 0},
        {.image = &img[0]}, {.image = &img[1]}, {.image = &img[2]},
        {.sampler = &samp}, {0}
    };
    VkDescriptorBufferInfo bi[8];
    VkDescriptorImageInfo ii[8];
    VkWriteDescriptorSet w[8];
    rn_vk_image *in[8], *out[8];
    unsigned nin = 0, nout = 0;
    memset(bi, 0xAA, sizeof(bi));
    memset(ii, 0xAA, sizeof(ii));

    int rc = fill_writes(&vk, "test", 4, kinds, binds, counts, statics, args, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, w, in, &nin, out, &nout);
    assert(!rc);
    // Binding 10: one write of two buffer descriptors, elements 0..1.
    assert(w[0].dstBinding == 10 && w[0].descriptorCount == 2 && w[0].pBufferInfo == &bi[0]);
    assert(bi[0].buffer == buf_a.buf && bi[0].offset == 4 && bi[0].range == 252);
    assert(bi[1].buffer == buf_b.buf && bi[1].offset == 0 && bi[1].range == 128);
    // Binding 20: one write of three image descriptors, elements 2..4.
    assert(w[1].dstBinding == 20 && w[1].descriptorCount == 3 && w[1].pImageInfo == &ii[2]);
    assert(ii[2].imageView == img[0].view && ii[3].imageView == img[1].view && ii[4].imageView == img[2].view);
    assert(nin == 3 && in[0] == &img[0] && in[1] == &img[1] && in[2] == &img[2] && nout == 0);
    // Binding 30: one dynamic sampler, element 5.
    assert(w[2].dstBinding == 30 && w[2].descriptorCount == 1 && w[2].pImageInfo == &ii[5] && ii[5].sampler == samp.s);
    // Binding 40: one static sampler, element 6, from `statics` and not from args.
    assert(w[3].dstBinding == 40 && w[3].descriptorCount == 1 && w[3].pImageInfo == &ii[6] && ii[6].sampler == statics[3]);

    // A missing element inside an array fails the whole write.
    const rn_vk_arg holed[7] = {
        {.buffer = &buf_a}, {.buffer = &buf_b},
        {.image = &img[0]}, {0}, {.image = &img[2]},
        {.sampler = &samp}, {0}
    };
    nin = nout = 0;
    assert(fill_writes(&vk, "test", 4, kinds, binds, counts, statics, holed, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, w, in, &nin, out, &nout) == 6);

    // A binding whose element total overflows the write arrays is refused before any arg is read.
    const unsigned huge[4] = {65, 1, 1, 1};
    assert(fill_writes(&vk, "test", 4, kinds, binds, huge, statics, args, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, w, in, &nin, out, &nout) == 6);

    // counts NULL: one element per binding, the pre-array layout.
    const rn_vk_arg flat[4] = {{.buffer = &buf_a}, {.image = &img[0]}, {.sampler = &samp}, {0}};
    nin = nout = 0;
    rc = fill_writes(&vk, "test", 4, kinds, binds, NULL, statics, flat, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, w, in, &nin, out, &nout);
    assert(!rc);
    assert(w[0].descriptorCount == 1 && w[0].pBufferInfo == &bi[0]);
    assert(w[1].descriptorCount == 1 && w[1].pImageInfo == &ii[1] && ii[1].imageView == img[0].view);
    assert(w[3].descriptorCount == 1 && ii[3].sampler == statics[3]);

    puts("descriptor array writes: PASS");
    return 0;
}
