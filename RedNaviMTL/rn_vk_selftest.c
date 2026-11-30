// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// rn_vk_selftest(): RADV inside the calling process. The shader is mesa-bridge/test/vk_dispatch.comp (v[i] = i * 3 + push), the same one vk_dispatch runs with the Vulkan loader.
#include "rn_vk.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

// One clear-less pass: the dirty staging of the target goes to the image and the image comes back to the staging.
static int bounce_pass(rn_vk *vk, rn_vk_image *target) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    const rn_vk_target t = {.image = target, .clear = 0, .color = {0, 0, 0, 0}, .discard = 0};
    const int rc = rn_vk_render_pass(batch, &t, 1, NULL, 0);
    const int done = rn_vk_render_batch_finish(batch);
    return rc == 0 && done == 0;
}

static uint8_t bounce_pat(size_t i, uint32_t level, uint32_t salt) {
    return (uint8_t)(i * 33u + level * 17u + salt * 71u);
}

// Fills the staging of one mip level with the pattern, or checks it against the pattern when check != 0.
// Returns the byte count, or the number of wrong bytes when checking.
static size_t bounce_level(rn_vk_image *img, uint32_t level, uint32_t salt, int check) {
    uint32_t extent[3];
    uint8_t *p = rn_vk_image_subresource(img, level, 0, extent);
    if (!p) return 0;
    const size_t n = (size_t)extent[0] * extent[1] * extent[2] * 4;
    size_t wrong = 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t want = bounce_pat(i, level, salt);
        if (check) wrong += p[i] != want;
        else p[i] = want;
    }
    return check ? wrong : n;
}

// Upload a pattern through the staged transfer and read it back: a single-level image over 1 MiB, a multi-level
// image whose staging is over 1 MiB, and a sub-1 MiB image. With RN_VK_DIRECT_TRANSFER=1 the same checks run
// against the direct host<->image copies (the preflight runs this twice, once per mode).
static int test_bounce_roundtrip(rn_vk *vk) {
    int fails = 0;
    struct { rn_vk_image *img; rn_vk_image *view; uint32_t levels; const char *what; } jobs[] = {
        {rn_vk_image_create_layout(vk, RN_VK_RGBA8, 1024, 1024, 1, 1, 1, 1, RN_IMAGE_2D), NULL, 1, "single level 4 MiB"},
        {rn_vk_image_create_layout(vk, RN_VK_RGBA8, 512, 512, 1, 1, 3, 1, RN_IMAGE_2D), NULL, 3, "three levels 1.3 MiB"},
        {rn_vk_image_create_layout(vk, RN_VK_RGBA8, 256, 256, 1, 1, 1, 1, RN_IMAGE_2D), NULL, 1, "single level 256 KiB"},
    };
    for (unsigned j = 0; j < sizeof(jobs) / sizeof(jobs[0]); j++) {
        rn_vk_image *img = jobs[j].img;
        if (!img || !rn_vk_image_ensure_staging(vk, img)) { fprintf(stderr, "rn_vk_selftest: %s: image failed\n", jobs[j].what); fails++; continue; }
        if (jobs[j].levels > 1)
            jobs[j].view = rn_vk_image_view_range(vk, img, RN_VK_RGBA8, NULL, 0, 1, 0, 1, RN_IMAGE_2D);
        rn_vk_image *target = jobs[j].view ? jobs[j].view : img;
        size_t filled = 0;
        for (uint32_t level = 0; level < jobs[j].levels; level++) filled += bounce_level(img, level, 0, 0);
        rn_vk_image_host_wrote(img);
        const int ok = target && bounce_pass(vk, target);
        size_t wrong = 0;
        for (uint32_t level = 0; level < jobs[j].levels; level++) wrong += bounce_level(img, level, 0, 1);
        fprintf(stderr, "rn_vk_selftest: bounce %s: %s (%zu bytes, %zu wrong)\n", jobs[j].what, ok && !wrong ? "PASS" : "FAIL", filled, wrong);
        if (!ok || wrong) fails++;
        if (jobs[j].view) rn_vk_image_destroy(vk, jobs[j].view);
        rn_vk_image_destroy(vk, img);
    }
    // A surface image: a dirty range of middle rows goes up and the rest of the image keeps its content.
    rn_vk_image *surf = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 777);
    if (!surf || !rn_vk_image_ensure_staging(vk, surf)) {
        fprintf(stderr, "rn_vk_selftest: bounce surface: image failed\n");
        fails++;
    } else {
        rn_vk_image_set_mirror_valid(surf, 1);
        const size_t row = 1024 * 4, total = row * 1024;
        uint8_t *st = rn_vk_image_staging(surf);
        for (size_t i = 0; i < total; i++) st[i] = bounce_pat(i, 0, 0);
        rn_vk_image_host_wrote(surf);
        int ok = bounce_pass(vk, surf);
        for (size_t i = 0; i < total && ok; i++) ok &= st[i] == bounce_pat(i, 0, 0);
        // Rows 100..599 change; the GPU copy of the other rows must survive.
        rn_vk_image_set_mirror_valid(surf, 1);
        for (size_t y = 100; y < 600; y++)
            for (size_t x = 0; x < row; x++) st[y * row + x] = bounce_pat(y * row + x, 0, 1);
        rn_vk_surface_host_wrote_rows(surf, 100, 600);
        ok &= bounce_pass(vk, surf);
        size_t wrong = 0;
        for (size_t y = 0; y < 1024; y++) {
            const uint32_t salt = y >= 100 && y < 600 ? 1 : 0;
            for (size_t x = 0; x < row; x++) wrong += st[y * row + x] != bounce_pat(y * row + x, 0, salt);
        }
        fprintf(stderr, "rn_vk_selftest: bounce surface rows: %s (%zu wrong of %zu)\n", ok && !wrong ? "PASS" : "FAIL", wrong, total);
        if (!ok || wrong) fails++;
        rn_vk_image_destroy(vk, surf);
    }
    return fails;
}

// The alive callback of the recycle test: only g_alive_sid can be reported gone, everything else stays alive.
// g_alive_calls counts the invocations; g_alive_all_gone reports every surface gone.
static uint32_t g_alive_sid;
static int g_alive_gone, g_alive_all_gone;
static unsigned g_alive_calls;
static int test_surface_alive(uint32_t sid) {
    g_alive_calls++;
    if (g_alive_all_gone) return 0;
    return sid == g_alive_sid ? !g_alive_gone : 1;
}

// Fill the packed staging of a surface image with a pattern (salt), upload it and read it back.
// Returns the number of bytes that differ from the pattern afterwards.
static size_t surface_roundtrip(rn_vk *vk, rn_vk_image *img, uint32_t salt) {
    if (!img || !rn_vk_image_ensure_staging(vk, img)) return (size_t)-1;
    rn_vk_image_set_mirror_valid(img, 1);
    uint32_t extent[3];
    uint8_t *p = rn_vk_image_subresource(img, 0, 0, extent);
    if (!p) return (size_t)-1;
    const size_t n = (size_t)extent[0] * extent[1] * extent[2] * rn_vk_format_texel_bytes(RN_VK_BGRA8);
    for (size_t i = 0; i < n; i++) p[i] = bounce_pat(i, 0, salt);
    rn_vk_image_host_wrote(img);
    if (!bounce_pass(vk, img)) return (size_t)-1;
    size_t wrong = 0;
    for (size_t i = 0; i < n; i++) wrong += p[i] != bounce_pat(i, 0, salt);
    return wrong;
}

// Cached images and host copies of surfaces that are gone are recycled for new surfaces. With
// RN_VK_SURFACE_RECYCLE=0 (a separate run: the flag is read once at open) nothing may be recycled.
static int test_surface_recycle(rn_vk *vk) {
    int fails = 0;
    const char *off = getenv("RN_VK_SURFACE_RECYCLE");
    const int recycleOff = off && strcmp(off, "0") == 0;
    rn_vk_set_surface_alive(test_surface_alive);
    unsigned img0 = 0, st0 = 0;
    rn_vk_recycle_stats(vk, &img0, &st0);
    if (recycleOff) {
        // A dead surface's image must not be handed to a new one.
        g_alive_sid = 9201; g_alive_gone = 1;
        rn_vk_image *donor = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 9201);
        if (!donor || surface_roundtrip(vk, donor, 9)) { fprintf(stderr, "rn_vk_selftest: recycle off donor: setup failed\n"); fails++; }
        rn_vk_image_destroy(vk, donor);
        rn_vk_image *fresh = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 9202);
        unsigned img1 = 0, st1 = 0;
        rn_vk_recycle_stats(vk, &img1, &st1);
        const int ok = fresh && img1 == img0 && st1 == st0 && surface_roundtrip(vk, fresh, 10) == 0;
        fprintf(stderr, "rn_vk_selftest: recycle off: %s\n", ok ? "PASS" : "FAIL");
        if (!ok) fails++;
        rn_vk_image_destroy(vk, fresh);
        rn_vk_set_surface_alive(NULL);
        return fails;
    }
    // (a) A dead surface's image is recycled for a new surface of the same shape: the counters move,
    // the host copy starts zeroed and a full upload leaves no byte of the old pattern behind.
    g_alive_sid = 9101; g_alive_gone = 1;
    rn_vk_image *a = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 9101);
    if (!a || surface_roundtrip(vk, a, 5)) { fprintf(stderr, "rn_vk_selftest: recycle donor: setup failed\n"); fails++; }
    rn_vk_image_destroy(vk, a);
    rn_vk_image *b = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 9102);
    unsigned img1 = 0, st1 = 0;
    rn_vk_recycle_stats(vk, &img1, &st1);
    int ok = b && img1 == img0 + 1;
    // The host copy of the recycled image was zeroed: nothing of pattern PA may be there.
    if (b) {
        if (!rn_vk_image_ensure_staging(vk, b)) ok = 0;
        else {
            const size_t n = 1024 * 1024 * 4;
            const uint8_t *st = rn_vk_image_staging(b);
            for (size_t i = 0; i < n && ok; i++) ok &= st[i] == 0;
        }
    }
    const size_t bWrong = ok && b ? surface_roundtrip(vk, b, 6) : (size_t)-1;
    ok &= bWrong == 0;
    fprintf(stderr, "rn_vk_selftest: recycle image: %s (images %u->%u, %zu wrong)\n", ok ? "PASS" : "FAIL", img0, img1, bWrong);
    if (!ok) fails++;
    rn_vk_image_destroy(vk, b);
    // (b) The same shape with the old surface still alive: nothing is recycled.
    g_alive_sid = 9102; g_alive_gone = 0;
    rn_vk_image *d = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 9103);
    rn_vk_recycle_stats(vk, &img1, &st1);
    ok = d && img1 == img0 + 1 && st1 == st0 && surface_roundtrip(vk, d, 7) == 0;
    fprintf(stderr, "rn_vk_selftest: recycle alive: %s\n", ok ? "PASS" : "FAIL");
    if (!ok) fails++;
    rn_vk_image_destroy(vk, d);
    // (c) Host copy only: a new image of another size takes the dead surface's stage when it fits the window.
    g_alive_sid = 9102; g_alive_gone = 1;
    rn_vk_recycle_stats(vk, &img0, &st0);
    rn_vk_image *c = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 896, 896, 9104);
    ok = c && surface_roundtrip(vk, c, 8) == 0;
    rn_vk_recycle_stats(vk, &img1, &st1);
    ok &= img1 == img0 && st1 == st0 + 1;
    fprintf(stderr, "rn_vk_selftest: recycle stage: %s (images %u->%u, stages %u->%u)\n", ok ? "PASS" : "FAIL", img0, img1, st0, st1);
    if (!ok) fails++;
    rn_vk_image_destroy(vk, c);
    // (d) A donor whose GPU seed is valid is not a donor.
    g_alive_sid = 9105; g_alive_gone = 1;
    rn_vk_image *e = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 9105);
    if (!e || !rn_vk_image_ensure_staging(vk, e)) { fprintf(stderr, "rn_vk_selftest: recycle seed donor: setup failed\n"); fails++; }
    else {
        rn_vk_image_set_gpu_seed(e, 42);
        rn_vk_image_destroy(vk, e);
        rn_vk_recycle_stats(vk, &img0, &st0);
        rn_vk_image *f = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1024, 1024, 9106);
        const size_t fWrong = f ? surface_roundtrip(vk, f, 11) : (size_t)-1;
        rn_vk_recycle_stats(vk, &img1, &st1);
        ok = f && img1 == img0 && st1 == st0 && fWrong == 0;
        fprintf(stderr, "rn_vk_selftest: recycle seeded donor: %s\n", ok ? "PASS" : "FAIL");
        if (!ok) fails++;
        rn_vk_image_destroy(vk, f);
    }
    // The alive callback is a kernel call: cheap filters must reject every non-donor before it runs. Forty idle
    // 64x64 surface images fill the cache; a request of another shape has no donor, so the C1 scan must not call
    // the callback, and neither must a staging request with no stage in the size window.
    g_alive_sid = 0; g_alive_gone = 0; g_alive_all_gone = 0;
    for (uint32_t i = 0; i < 40; i++) {
        rn_vk_image *filler = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 64, 64, 9300 + i);
        if (!filler || !rn_vk_image_ensure_staging(vk, filler)) {
            fprintf(stderr, "rn_vk_selftest: recycle fillers: setup failed\n");
            fails++;
            break;
        }
        rn_vk_image_destroy(vk, filler);
    }
    g_alive_all_gone = 1;
    g_alive_calls = 0;
    rn_vk_image *probe = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 320, 240, 9400);
    const unsigned c1Calls = g_alive_calls;
    rn_vk_image *big = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 2048, 2048, 9401);
    g_alive_calls = 0;
    const int bigStaged = big && rn_vk_image_ensure_staging(vk, big);
    const unsigned stageCalls = g_alive_calls;
    ok = probe && big && bigStaged && c1Calls == 0 && stageCalls == 0;
    fprintf(stderr, "rn_vk_selftest: recycle lookup budget: %s (c1 calls %u, stage calls %u)\n",
            ok ? "PASS" : "FAIL", c1Calls, stageCalls);
    if (!ok) fails++;
    rn_vk_image_destroy(vk, probe);
    rn_vk_image_destroy(vk, big);
    g_alive_all_gone = 0;
    rn_vk_set_surface_alive(NULL);
    // Evicted staging buffers (>= 1 MiB) enter stagePool and are reused without needing an alive callback.
    {
        rn_vk_image *ev[4] = {0};
        int setupOk = 1;
        for (unsigned i = 0; i < 4; i++) {
            ev[i] = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 2048, 2048, 9500 + i);
            if (!ev[i] || !rn_vk_image_ensure_staging(vk, ev[i])) { setupOk = 0; break; }
        }
        for (unsigned i = 0; i < 4; i++) if (ev[i]) rn_vk_image_destroy(vk, ev[i]);
        rn_vk_recycle_stats(vk, &img0, &st0);
        rn_vk_image *reused = rn_vk_image_create_surface(vk, RN_VK_BGRA8, 1920, 1920, 9510);
        const int staged = reused && rn_vk_image_ensure_staging(vk, reused);
        rn_vk_recycle_stats(vk, &img1, &st1);
        const int poolOk = setupOk && staged && img1 == img0 && st1 == st0 + 1;
        fprintf(stderr, "rn_vk_selftest: recycle stage pool: %s (stages %u->%u)\n", poolOk ? "PASS" : "FAIL", st0, st1);
        if (!poolOk) fails++;
        rn_vk_image_destroy(vk, reused);
    }
    return fails;
}

__attribute__((visibility("default"))) int rn_vk_selftest(const char *dir) {
    // The recycle tests below need cache pressure to evict: pin the small budgets
    // they were written against instead of depending on whatever budget policy the
    // production build derives, unless the caller already chose them.
    if (!getenv("RN_VK_IMAGE_CACHE_MB")) setenv("RN_VK_IMAGE_CACHE_MB", "96", 0);
    if (!getenv("RN_VK_IMAGE_CACHE_STAGE_MB")) setenv("RN_VK_IMAGE_CACHE_STAGE_MB", "48", 0);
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
    const int bounced = test_bounce_roundtrip(vk) == 0;
    const int recycled = test_surface_recycle(vk) == 0;
    rn_vk_compute_destroy(vk, c);
    rn_vk_buffer_destroy(vk, b);
    rn_vk_close(vk);
    return bad || !pitched_copy || !bounced || !recycled ? 1 : 0;
}
