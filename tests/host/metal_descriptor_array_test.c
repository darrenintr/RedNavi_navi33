// Exercise the descriptor-array write path (fill_writes) without a GPU or a Vulkan loader: a binding whose rn_vk_binding.count
// is N consumes N consecutive rn_vk_arg elements and produces one write of descriptorCount N.
#include "../../RedNaviMTL/rn_vk.c"
#include <assert.h>
#include <limits.h>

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
    VkBufferView views[8];
    VkWriteDescriptorSet w[8];
    rn_vk_image *in[8], *out[8];
    unsigned nin = 0, nout = 0;
    memset(bi, 0xAA, sizeof(bi));
    memset(ii, 0xAA, sizeof(ii));

    int rc = fill_writes(&vk, "test", 4, kinds, binds, counts, statics, NULL, args, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout);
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
    assert(fill_writes(&vk, "test", 4, kinds, binds, counts, statics, NULL, holed, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);

    // A binding whose element total overflows the write arrays is refused before any arg is read.
    const unsigned huge[4] = {65, 1, 1, 1};
    assert(fill_writes(&vk, "test", 4, kinds, binds, huge, statics, NULL, args, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);

    // counts NULL: one element per binding, the pre-array layout.
    const rn_vk_arg flat[4] = {{.buffer = &buf_a}, {.image = &img[0]}, {.sampler = &samp}, {0}};
    nin = nout = 0;
    rc = fill_writes(&vk, "test", 4, kinds, binds, NULL, statics, NULL, flat, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout);
    assert(!rc);
    assert(w[0].descriptorCount == 1 && w[0].pBufferInfo == &bi[0]);
    assert(w[1].descriptorCount == 1 && w[1].pImageInfo == &ii[1] && ii[1].imageView == img[0].view);
    assert(w[3].descriptorCount == 1 && ii[3].sampler == statics[3]);

    // Texel buffer arrays after a scalar buffer: one view per element, taken from the arg's own handle.
    rn_vk_image tx[4] = {
        {.isBufferView = 1, .bufView = (VkBufferView)0x31, .uniformTexel = 1, .storage = 1},
        {.isBufferView = 1, .bufView = (VkBufferView)0x32, .uniformTexel = 1, .storage = 1},
        {.isBufferView = 1, .bufView = (VkBufferView)0x33, .uniformTexel = 0, .storage = 1},
        {.isBufferView = 1, .bufView = (VkBufferView)0x34, .uniformTexel = 1, .storage = 0}};
    memset(views, 0xAA, sizeof(views));
    const unsigned tkinds[2] = {RN_VK_BUFFER, RN_VK_UNIFORM_TEXEL_BUFFER};
    const unsigned tbinds[2] = {5, 6};
    const unsigned tcounts[2] = {1, 2};
    const rn_vk_arg targs[3] = {{.buffer = &buf_a}, {.image = &tx[0]}, {.image = &tx[1]}};
    nin = nout = 0;
    rc = fill_writes(&vk, "test", 2, tkinds, tbinds, tcounts, NULL, NULL, targs, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout);
    assert(!rc && w[0].descriptorCount == 1 && w[0].pBufferInfo == &bi[0]);
    assert(w[1].dstBinding == 6 && w[1].descriptorCount == 2 && w[1].pTexelBufferView == &views[1]);
    assert(views[1] == tx[0].bufView && views[2] == tx[1].bufView && views[1] != views[2]);
    const rn_vk_arg uniformOnly[3] = {{.buffer = &buf_a}, {.image = &tx[0]}, {.image = &tx[3]}};
    assert(fill_writes(&vk, "test", 2, tkinds, tbinds, tcounts, NULL, NULL, uniformOnly, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 0);
    const rn_vk_arg badUniform[3] = {{.buffer = &buf_a}, {.image = &tx[0]}, {.image = &tx[2]}};
    assert(fill_writes(&vk, "test", 2, tkinds, tbinds, tcounts, NULL, NULL, badUniform, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);

    const unsigned skinds[2] = {RN_VK_BUFFER, RN_VK_STORAGE_TEXEL_BUFFER};
    const rn_vk_arg sargs[3] = {{.buffer = &buf_a}, {.image = &tx[1]}, {.image = &tx[0]}};
    memset(views, 0xAA, sizeof(views));
    rc = fill_writes(&vk, "test", 2, skinds, tbinds, tcounts, NULL, NULL, sargs, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout);
    assert(!rc && w[1].descriptorCount == 2 && w[1].pTexelBufferView == &views[1]);
    assert(views[1] == tx[1].bufView && views[2] == tx[0].bufView);
    const rn_vk_arg noStorage[3] = {{.buffer = &buf_a}, {.image = &tx[1]}, {.image = &tx[3]}};
    assert(fill_writes(&vk, "test", 2, skinds, tbinds, tcounts, NULL, NULL, noStorage, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);
    const rn_vk_arg notView[3] = {{.buffer = &buf_a}, {.image = &tx[1]}, {.image = &img[0]}};
    assert(fill_writes(&vk, "test", 2, tkinds, tbinds, tcounts, NULL, NULL, notView, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);

    // A second binding of UINT_MAX descriptors cannot overflow the element total.
    const unsigned maxCounts[2] = {1, UINT_MAX};
    assert(fill_writes(&vk, "test", 2, tkinds, tbinds, maxCounts, NULL, NULL, targs, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);
    const unsigned zeroCounts[2] = {1, 0};
    assert(fill_writes(&vk, "test", 2, tkinds, tbinds, zeroCounts, NULL, NULL, targs, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);

    // A storage mip chain: one view per level of one image, null descriptors past its levels (nullDescriptor), the image listed once.
    rn_vk_image mip = {.img = (VkImage)0x31, .storage = 1, .levels = 2, .samples = VK_SAMPLE_COUNT_1_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D, .fmt = VK_FORMAT_R8G8B8A8_UNORM};
    rn_vk_image other = {.view = (VkImageView)0x32, .storage = 1, .levels = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D, .fmt = VK_FORMAT_R8G8B8A8_UNORM};
    mip.storageLevels[0] = (VkImageView)0x40;
    mip.storageLevels[1] = (VkImageView)0x41;
    const unsigned mkinds[1] = {RN_VK_STORAGE_MIP_CHAIN}, mbinds[1] = {5}, mcounts[1] = {4};
    const rn_vk_arg margs[4] = {{.image = &mip}, {.image = &mip}, {.image = &mip}, {.image = &mip}};
    const rn_vk_arg mixed[4] = {{.image = &mip}, {.image = &mip}, {.image = &other}, {.image = &mip}};
    vk.nullDescriptor = 1;
    nin = nout = 0;
    rc = fill_writes(&vk, "test", 1, mkinds, mbinds, mcounts, NULL, NULL, margs, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout);
    assert(!rc && w[0].descriptorCount == 4 && w[0].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && w[0].pImageInfo == &ii[0]);
    assert(ii[0].imageView == (VkImageView)0x40 && ii[1].imageView == (VkImageView)0x41);
    assert(ii[0].imageView != ii[1].imageView && ii[2].imageView == VK_NULL_HANDLE && ii[3].imageView == VK_NULL_HANDLE);
    assert(nin == 1 && nout == 1 && in[0] == &mip && out[0] == &mip);
    nin = nout = 0;
    assert(fill_writes(&vk, "test", 1, mkinds, mbinds, mcounts, NULL, NULL, mixed, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);
    vk.nullDescriptor = 0;
    assert(fill_writes(&vk, "test", 1, mkinds, mbinds, mcounts, NULL, NULL, margs, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 6);
    vk.nullDescriptor = 1;

    // Exactly 64 elements: 2 buffers, 46 uniform texel views and 16 samplers, each in its own location.
    {
        enum { N = RN_VK_MAX_BINDINGS };
        _Static_assert(N == 64, "the fixed element total");
        rn_vk_buffer fb[2] = {{.buf = (VkBuffer)0xB0, .size = 512}, {.buf = (VkBuffer)0xB1, .size = 256}};
        rn_vk_image ft[46];
        rn_vk_sampler fs[16];
        rn_vk_arg fa[N] = {{0}};
        fa[0] = (rn_vk_arg){.buffer = &fb[0], .offset = 8};
        fa[1] = (rn_vk_arg){.buffer = &fb[1], .offset = 16};
        for (unsigned i = 0; i < 46; i++) {
            ft[i] = (rn_vk_image){.isBufferView = 1, .bufView = (VkBufferView)(uintptr_t)(0x1000 + i), .uniformTexel = 1};
            fa[2 + i].image = &ft[i];
        }
        for (unsigned i = 0; i < 16; i++) {
            fs[i] = (rn_vk_sampler){.s = (VkSampler)(uintptr_t)(0x2000 + i)};
            fa[48 + i].sampler = &fs[i];
        }
        const unsigned fk[3] = {RN_VK_BUFFER, RN_VK_UNIFORM_TEXEL_BUFFER, RN_VK_SAMPLER};
        const unsigned fbn[3] = {1, 2, 3};
        const unsigned fc[3] = {2, 46, 16};
        VkDescriptorBufferInfo fbi[N]; VkDescriptorImageInfo fii[N]; VkBufferView fv[N]; VkWriteDescriptorSet fw[3];
        rn_vk_image *fin[N], *fout[N];
        unsigned fnin = 0, fnout = 0;
        memset(fbi, 0, sizeof(fbi)); memset(fii, 0, sizeof(fii)); memset(fv, 0, sizeof(fv));
        assert(!fill_writes(&vk, "test", 3, fk, fbn, fc, NULL, NULL, fa, (VkDescriptorSet)1, VK_NULL_HANDLE, fbi, fii, fv, fw, fin, &fnin, fout, &fnout));
        assert(fw[0].descriptorCount == 2 && fw[0].pBufferInfo == &fbi[0] && fbi[0].buffer == fb[0].buf && fbi[0].offset == 8 && fbi[1].buffer == fb[1].buf && fbi[1].offset == 16);
        assert(fw[1].descriptorCount == 46 && fw[1].pTexelBufferView == &fv[2]);
        for (unsigned i = 0; i < 46; i++) assert(fv[2 + i] == (VkBufferView)(uintptr_t)(0x1000 + i));
        assert(fw[2].descriptorCount == 16 && fw[2].pImageInfo == &fii[48]);
        for (unsigned i = 0; i < 16; i++) assert(fii[48 + i].sampler == (VkSampler)(uintptr_t)(0x2000 + i));
        assert(fii[63].sampler == (VkSampler)(uintptr_t)0x200F);
        const unsigned over[3] = {2, 46, 17};
        assert(fill_writes(&vk, "test", 3, fk, fbn, over, NULL, NULL, fa, (VkDescriptorSet)1, VK_NULL_HANDLE, fbi, fii, fv, fw, fin, &fnin, fout, &fnout) == 6);
    }

    puts("descriptor array writes: PASS");
    return 0;
}
