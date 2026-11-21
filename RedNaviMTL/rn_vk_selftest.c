// rn_vk_selftest(): RADV inside the calling process. The shader is mesa-bridge/test/vk_dispatch.comp (v[i] = i * 3 + push), the same one vk_dispatch runs with the Vulkan loader.
#include "rn_vk.h"
#include <stdio.h>
#include "../mesa-bridge/test/vk_dispatch_spv.h"

static int test_pitched_gpu_copy(rn_vk *vk) {
    enum { width = 5, height = 3, pitch = 256 };
    rn_vk_buffer *source = rn_vk_buffer_create(vk, height * pitch);
    rn_vk_image *image = rn_vk_image_create_surface(vk, RN_VK_BGRA8, width, height, 0);
    int passed = 0;
    if (source && image) {
        uint32_t *words = rn_vk_buffer_contents(source);
        for (unsigned y = 0; y < height; y++) {
            for (unsigned x = 0; x < pitch / sizeof(*words); x++)
                words[y * pitch / sizeof(*words) + x] = x < width ? 0xff100000u | (y << 8) | x : 0xdeadbeefu;
        }
        rn_vk_image_set_mirror_valid(image, 1);
        if (rn_vk_surface_copy_from_host(vk, image, source, pitch) == 1 &&
            !rn_vk_image_mirror_valid(image) && rn_vk_image_sync_to_host(vk, image)) {
            const uint32_t *readback = rn_vk_image_staging(image);
            passed = readback != NULL;
            for (unsigned y = 0; readback && y < height; y++)
                for (unsigned x = 0; x < width; x++)
                    passed &= readback[y * width + x] == (0xff100000u | (y << 8) | x);
        }
    }
    rn_vk_image_destroy(vk, image);
    rn_vk_buffer_destroy(vk, source);
    fprintf(stderr, "rn_vk_selftest: GPU copy from padded host rows: %s\n", passed ? "PASS" : "FAIL");
    return passed;
}

__attribute__((visibility("default"))) int rn_vk_selftest(const char *dir) {
    char err[200] = "";
    rn_vk *vk = rn_vk_open(dir, err, sizeof(err));
    if (!vk) { fprintf(stderr, "rn_vk_open failed: %s\n", err); return 10; }
    fprintf(stderr, "rn_vk: device %s\n", rn_vk_device_name(vk));
    const uint32_t groups = 4, count = groups * 64, add = 7;
    rn_vk_buffer *b = rn_vk_buffer_create(vk, count * 4);
    const rn_vk_binding bind0 = {0, 1, RN_VK_BUFFER, NULL};
    rn_vk_compute *c = rn_vk_compute_create(vk, (const uint32_t *)vk_dispatch_spv, vk_dispatch_spv_len, 1, &bind0, 4, 0);
    if (!b || !c) { fprintf(stderr, "buffer or pipeline failed\n"); return 11; }
    uint32_t *p = rn_vk_buffer_contents(b);
    for (uint32_t i = 0; i < count; i++) p[i] = 0xdeadbeef;
    const rn_vk_arg arg0 = {.buffer = b};
    int rc = rn_vk_dispatch(vk, c, &arg0, &add, (const uint32_t[3]){groups, 1, 1}, NULL);
    if (rc) { fprintf(stderr, "dispatch failed: %d\n", rc); return 12; }
    uint32_t bad = 0;
    for (uint32_t i = 0; i < count; i++) if (p[i] != i * 3u + add) bad++;
    fprintf(stderr, "rn_vk_selftest: %u of %u values wrong\n", bad, count);
    // The image of a surface is reused for that surface, with its host copy: the mirror of the surface survives, so that an unchanged
    // surface is compared and neither copied nor uploaded. Another surface does not get that image.
    {
        const uint32_t surface = 4242;
        rn_vk_image *im = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 64, 32, surface);
        if (!im || !rn_vk_image_ensure_staging(vk, im)) { fprintf(stderr, "the image of the surface failed\n"); return 13; }
        if (rn_vk_image_mirror_valid(im)) { fprintf(stderr, "a fresh mirror is not valid\n"); return 14; }
        rn_vk_image_set_mirror_valid(im, 1);
        rn_vk_image_destroy(vk, im);
        rn_vk_image *again = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 64, 32, surface);
        if (again != im) { fprintf(stderr, "the image of the surface was not reused\n"); return 15; }
        if (!rn_vk_image_mirror_valid(again)) { fprintf(stderr, "the mirror of the surface did not survive\n"); return 16; }
        rn_vk_image_destroy(vk, again);
        rn_vk_image *other = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 64, 32, surface + 1);
        if (other == im) { fprintf(stderr, "the image of a surface was given to another surface\n"); return 17; }
        if (rn_vk_image_mirror_valid(other)) { fprintf(stderr, "another surface has a mirror\n"); return 18; }
        rn_vk_image_destroy(vk, other);
        fprintf(stderr, "rn_vk_selftest: the image of a surface is reused with its mirror\n");
    }
    const int pitched_copy = test_pitched_gpu_copy(vk);
    rn_vk_compute_destroy(vk, c);
    rn_vk_buffer_destroy(vk, b);
    rn_vk_close(vk);
    return bad || !pitched_copy ? 1 : 0;
}
