#include "rn_vk.h"
#include "vk_draw_spv.h"
#include "rn_mtl_color_spv.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static unsigned reference_channel(double linear, int srgb) {
    linear = fmax(0, fmin(1, linear));
    if (srgb)
        linear = linear <= 0.0031308 ? 12.92 * linear : 1.055 * pow(linear, 1.0 / 2.4) - 0.055;
    return (unsigned)lround(255.0 * linear);
}

static int render(rn_vk *vk, rn_vk_image *image, rn_vk_image *depth, rn_vk_render *pipe, const float color[4]) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    rn_vk_target target = {.image = image, .clear = 1, .color = {color[0], color[1], color[2], color[3]}};
    rn_vk_depth_target ds = {.image = depth, .clear_depth = 1, .depth = 1};
    rn_vk_draw draw = {.pipe = pipe, .vertex_count = 3, .instance_count = 1,
        .has_scissor = 1, .scissor = {0, 6, 2, 2}};
    int result = rn_vk_render_pass_attachments(batch, &target, 1, depth ? &ds : NULL, pipe ? &draw : NULL, pipe != NULL);
    if (result) {
        fprintf(stderr, "render encoding failed (%d)\n", result);
        rn_vk_render_batch_abort(batch);
        return 0;
    }
    result = rn_vk_render_batch_finish(batch);
    if (result) fprintf(stderr, "render submission failed (%d)\n", result);
    return result == 0;
}

static int check_formats(rn_vk *vk, int storage, int format, int bgra, int srgb, const char *name) {
    static const float colors[][4] = {
        {1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1},
        {0, 0, 0, 1}, {0.003f, 0.003f, 0.003f, 1}, {0.018f, 0.018f, 0.018f, 1},
        {0.18f, 0.18f, 0.18f, 1}, {0.5f, 0.5f, 0.5f, 1}, {1, 1, 1, 1},
        {0.12f, 0.30f, 0.70f, 0.40f},
    };
    rn_vk_image *root = rn_vk_image_create(vk, storage, 8, 8);
    rn_vk_image *image = root && storage != format ?
        rn_vk_image_view_range(vk, root, format, NULL, 0, 1, 0, 1, RN_IMAGE_2D) : root;
    rn_vk_image *depth = rn_vk_image_create(vk, RN_VK_DEPTH32, 8, 8);
    rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {format}, .topology = 3, .blend = {{.write_mask = 15}}};
    rn_vk_render *draw = rn_vk_render_create(vk, &desc);
    desc.depth_stencil_format = RN_VK_DEPTH32;
    desc.depth.depth_compare = 7; // VK_COMPARE_OP_ALWAYS
    rn_vk_render *draw_depth = rn_vk_render_create(vk, &desc);
    int ok = root && image && depth && draw && draw_depth;
    if (!ok) fprintf(stderr, "%s could not create rendering resources\n", name);
    unsigned mismatches = 0;
    for (unsigned mode = 0; ok && mode < 3; mode++) {
        static const char *paths[] = {"clear-only", "clear+draw", "clear+draw+depth"};
        unsigned bad = 0;
        for (unsigned i = 0; i < sizeof(colors) / sizeof(*colors); i++) {
            if (!render(vk, image, mode == 2 ? depth : NULL, mode == 1 ? draw : mode == 2 ? draw_depth : NULL, colors[i])) {
                bad++;
                break;
            }
            const uint8_t *pixels = rn_vk_image_staging(root);
            const uint8_t *actual = pixels + 63 * 4;
            unsigned expected[4] = {reference_channel(colors[i][bgra ? 2 : 0], srgb),
                reference_channel(colors[i][1], srgb), reference_channel(colors[i][bgra ? 0 : 2], srgb),
                reference_channel(colors[i][3], 0)};
            if (i == 6 || i == 9)
                printf("%s %s sample=%u target=%u,%u,%u,%u cpu=%u,%u,%u,%u\n", name, paths[mode], i,
                    actual[0], actual[1], actual[2], actual[3], expected[0], expected[1], expected[2], expected[3]);
            for (unsigned px = 0; px < 64; px++) {
                const unsigned red[4] = {bgra ? 0 : 255, 0, bgra ? 255 : 0, 255};
                const unsigned *want = mode && px % 8 < 2 && px / 8 >= 6 ? red : expected;
                for (unsigned c = 0; c < 4; c++) {
                    if (abs((int)pixels[px * 4 + c] - (int)want[c]) <= 1) continue;
                    bad++;
                    break;
                }
            }
        }
        printf("%s %s mismatched pixels=%u\n", name, paths[mode], bad);
        mismatches += bad;
    }
    if (draw_depth) rn_vk_render_destroy(vk, draw_depth);
    if (draw) rn_vk_render_destroy(vk, draw);
    if (depth) rn_vk_image_destroy(vk, depth);
    if (image && image != root) rn_vk_image_destroy(vk, image);
    if (root) rn_vk_image_destroy(vk, root);
    return ok && !mismatches;
}

enum { WIDTH = 16, HEIGHT = 6 };
typedef struct { float offsets[4], matrix[4], overlay[4]; } shader_params;

static const uint8_t video_samples[][3] = {
    {16, 128, 128}, {235, 128, 128}, {81, 90, 240}, {145, 54, 34},
    {41, 240, 110}, {128, 128, 128}, {120, 100, 172}, {180, 202, 100},
};

static int render_fixture(rn_vk *vk, rn_vk_image *dst, rn_vk_render *pipe, const rn_vk_arg args[3], const float clear[4]) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    const rn_vk_target target = {.image = dst, .clear = 1, .color = {clear[0], clear[1], clear[2], clear[3]}};
    // Enlarge the fixture triangle so it covers the entire target.
    const rn_vk_draw draw = {.pipe = pipe, .fargs = args, .vertex_count = 3, .instance_count = 1,
        .has_viewport = 1, .viewport = {0, -3 * HEIGHT, 4 * WIDTH, 4 * HEIGHT, 0, 1}};
    const int rc = rn_vk_render_pass(batch, &target, 1, &draw, 1);
    if (rc) {
        fprintf(stderr, "fixture render pass failed (%d)\n", rc);
        rn_vk_render_batch_abort(batch);
        return 0;
    }
    return rn_vk_render_batch_finish(batch) == 0;
}

static unsigned pixel_errors(const uint8_t *bgra, const unsigned rgba[4], int tolerance) {
    return abs((int)bgra[2] - (int)rgba[0]) > tolerance || abs((int)bgra[1] - (int)rgba[1]) > tolerance ||
        abs((int)bgra[0] - (int)rgba[2]) > tolerance || abs((int)bgra[3] - (int)rgba[3]) > tolerance;
}

static double monotonic_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static int compare_ms(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// Exercise repeated page-aligned parameter ranges. Every range draws its
// own column, so aliasing two descriptors cannot pass the pixel check.
static int descriptor_ring(rn_vk *vk) {
    enum { columns = 32, rows = 4, draws = columns * 8, stride = 4096, warmup = 12, frames = 100 };
    const rn_vk_binding bindings[] = {{.binding = 0, .kind = RN_VK_SAMPLED_IMAGE},
        {.binding = 1, .kind = RN_VK_SAMPLED_IMAGE}, {.binding = 2, .kind = RN_VK_BUFFER}};
    const rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)rn_mtl_color_frag_spv, .fs_bytes = sizeof(rn_mtl_color_frag_spv),
        .fbinds = bindings, .nfbind = 3, .ntargets = 1, .target_formats = {RN_VK_BGRA8},
        .topology = 3, .blend = {{.write_mask = 15}}};
    rn_vk_render *pipe = rn_vk_render_create(vk, &desc);
    rn_vk_image *target = rn_vk_image_create(vk, RN_VK_BGRA8, columns, rows);
    rn_vk_image *tex = rn_vk_image_create(vk, RN_VK_R8, 1, 1);
    rn_vk_buffer *buffer = rn_vk_buffer_create(vk, columns * stride);
    rn_vk_draw *ring = calloc(draws, sizeof(*ring));
    rn_vk_arg args[columns][3];
    double record[frames], total[frames];
    int ok = 0;
    if (!pipe || !target || !tex || !buffer || !ring) goto done;
    uint8_t *mapped = rn_vk_buffer_contents(buffer);
    if (!mapped) goto done;
    for (unsigned i = 0; i < columns; i++) {
        args[i][0] = args[i][1] = (rn_vk_arg){.image = tex};
        args[i][2] = (rn_vk_arg){.buffer = buffer, .offset = i * stride};
    }
    for (unsigned i = 0; i < draws; i++)
        ring[i] = (rn_vk_draw){.pipe = pipe, .fargs = args[i % columns], .vertex_count = 3, .instance_count = 1,
            .has_viewport = 1, .viewport = {0, -3 * rows, 4 * columns, 4 * rows, 0, 1},
            .has_scissor = 1, .scissor = {i % columns, 0, 1, rows}};
    const rn_vk_target color = {.image = target, .clear = 1};
    for (unsigned f = 0; f < warmup + frames; f++) {
        const double start = monotonic_ms();
        for (unsigned i = 0; i < columns; i++)
            *(shader_params *)(mapped + i * stride) = (shader_params){.overlay = {i * 8 / 255.f, f % 2, 0, 1}};
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
        if (!batch) goto done;
        const double begin = monotonic_ms();
        if (rn_vk_render_pass(batch, &color, 1, ring, draws)) {
            rn_vk_render_batch_abort(batch);
            goto done;
        }
        const double encoded = monotonic_ms();
        if (rn_vk_render_batch_finish(batch)) goto done;
        const double end = monotonic_ms();
        const uint8_t *pixels = rn_vk_image_staging(target);
        if (!pixels) goto done;
        for (unsigned px = 0; px < rows * columns; px++) {
            const unsigned want[] = {(px % columns) * 8, (f % 2) * 255, 0, 255};
            if (pixel_errors(pixels + px * 4, want, 1)) {
                fprintf(stderr, "descriptor ring: frame %u pixel %u differs from reference\n", f, px);
                goto done;
            }
        }
        if (f >= warmup) { record[f - warmup] = encoded - begin; total[f - warmup] = end - start; }
    }
    qsort(record, frames, sizeof(*record), compare_ms);
    qsort(total, frames, sizeof(*total), compare_ms);
    printf("descriptor ring: %s, %u draws/frame, %u measured, pixels PASS; "
        "record p50/p95 %.3f/%.3f ms, through completion p50/p95 %.3f/%.3f ms\n",
        rn_vk_device_name(vk), draws, frames, record[49], record[94], total[49], total[94]);
    ok = 1;
done:
    free(ring);
    if (buffer) rn_vk_buffer_destroy(vk, buffer);
    if (tex) rn_vk_image_destroy(vk, tex);
    if (target) rn_vk_image_destroy(vk, target);
    if (pipe) rn_vk_render_destroy(vk, pipe);
    return ok;
}

static int check_conversion_and_blend(rn_vk *vk) {
    rn_vk_image *luma = rn_vk_image_create(vk, RN_VK_R8, WIDTH, HEIGHT);
    rn_vk_image *chroma = rn_vk_image_create(vk, RN_VK_RG8, WIDTH / 2, HEIGHT / 2);
    rn_vk_image *video = rn_vk_image_create(vk, RN_VK_BGRA8, WIDTH, HEIGHT);
    rn_vk_image *composite = rn_vk_image_create(vk, RN_VK_BGRA8_SRGB, WIDTH, HEIGHT);
    rn_vk_buffer *params = rn_vk_buffer_create(vk, sizeof(shader_params));
    static const rn_vk_binding bindings[] = {
        {.binding = 0, .kind = RN_VK_SAMPLED_IMAGE}, {.binding = 1, .kind = RN_VK_SAMPLED_IMAGE},
        {.binding = 2, .kind = RN_VK_BUFFER},
    };
    rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)rn_mtl_color_frag_spv, .fs_bytes = sizeof(rn_mtl_color_frag_spv),
        .fbinds = bindings, .nfbind = 3, .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3,
        .blend = {{.write_mask = 15}}};
    rn_vk_render *convert = rn_vk_render_create(vk, &desc);
    desc.target_formats[0] = RN_VK_BGRA8_SRGB;
    desc.blend[0] = (rn_vk_blend){.enabled = 1, .src_rgb = 1, .dst_rgb = 7, .src_a = 1, .dst_a = 7, .write_mask = 15};
    rn_vk_render *blend = rn_vk_render_create(vk, &desc);
    int ok = luma && chroma && video && composite && params && convert && blend;
    if (!ok) fprintf(stderr, "could not create conversion/blend fixture resources\n");
    else {
        uint8_t *yp = rn_vk_image_staging(luma), *uv = rn_vk_image_staging(chroma);
        for (unsigned y = 0; y < HEIGHT; y++) {
            for (unsigned x = 0; x < WIDTH; x++) yp[y * WIDTH + x] = video_samples[(x / 2 + y / 2) % 8][0];
        }
        for (unsigned y = 0; y < HEIGHT / 2; y++) {
            for (unsigned x = 0; x < WIDTH / 2; x++) memcpy(uv + y * WIDTH + x * 2, video_samples[(x + y) % 8] + 1, 2);
        }
        rn_vk_image_host_wrote(luma);
        rn_vk_image_host_wrote(chroma);
        const rn_vk_arg args[] = {{.image = luma}, {.image = chroma}, {.buffer = params}};
        shader_params *p = rn_vk_buffer_contents(params);
        static const struct { const char *name; double kr, kb; } matrices[] = {
            {"BT.601", 0.299, 0.114}, {"BT.709", 0.2126, 0.0722}, {"BT.2020 NCL", 0.2627, 0.0593},
        };
        for (unsigned m = 0; m < sizeof(matrices) / sizeof(*matrices); m++) {
            const double kr = matrices[m].kr, kb = matrices[m].kb, kg = 1.0 - kr - kb;
            for (unsigned full = 0; full < 2; full++) {
                const double bias = full ? 0 : 16, yr = full ? 255 : 219, cr = full ? 255 : 224;
                *p = (shader_params){.offsets = {bias, 128, 1.0 / yr, 1.0 / cr},
                    .matrix = {2 * (1 - kr), -2 * kb * (1 - kb) / kg, -2 * kr * (1 - kr) / kg, 2 * (1 - kb)}};
                const int drawn = render_fixture(vk, video, convert, args, (const float[4]){0, 0, 0, 0});
                unsigned errors = 0;
                const uint8_t *px = rn_vk_image_staging(video);
                if (drawn) for (unsigned i = 0; i < WIDTH * HEIGHT; i++) {
                    const uint8_t *sample = video_samples[(i % WIDTH / 2 + i / WIDTH / 2) % 8];
                    const double y = (sample[0] - bias) / yr;
                    const double red = y + (sample[2] - 128) / cr * (2 - 2 * kr);
                    const double blue = y + (sample[1] - 128) / cr * (2 - 2 * kb);
                    const double green = (y - kr * red - kb * blue) / kg;
                    const unsigned expected[] = {reference_channel(red, 0), reference_channel(green, 0),
                        reference_channel(blue, 0), 255};
                    errors += pixel_errors(px + i * 4, expected, 1);
                }
                printf("%s %s NV12 matrix conversion: rendered=%d mismatched pixels=%u\n",
                    matrices[m].name, full ? "full" : "limited", drawn, errors);
                ok &= drawn && !errors;
            }
        }
        const float bg[] = {0.07f, 0.3f, 0.45f, 0.75f};
        *p = (shader_params){.overlay = {0.32f, 0.04f, 0.17f, 0.4f}};
        const int drawn = render_fixture(vk, composite, blend, args, bg);
        unsigned errors = 0, expected[4];
        for (unsigned c = 0; c < 4; c++) expected[c] = reference_channel(p->overlay[c] + bg[c] * 0.6, c != 3);
        if (drawn) {
            const uint8_t *px = rn_vk_image_staging(composite);
            for (unsigned i = 0; i < WIDTH * HEIGHT; i++) errors += pixel_errors(px + i * 4, expected, 1);
            printf("premultiplied source-over sRGB target BGRA=%u,%u,%u,%u cpu=%u,%u,%u,%u mismatched pixels=%u\n",
                px[0], px[1], px[2], px[3], expected[2], expected[1], expected[0], expected[3], errors);
        }
        ok &= drawn && !errors;
    }
    if (blend) rn_vk_render_destroy(vk, blend);
    if (convert) rn_vk_render_destroy(vk, convert);
    if (params) rn_vk_buffer_destroy(vk, params);
    rn_vk_image_destroy(vk, composite);
    rn_vk_image_destroy(vk, video);
    rn_vk_image_destroy(vk, chroma);
    rn_vk_image_destroy(vk, luma);
    return ok;
}

static int check_storage_view(rn_vk *vk, rn_vk_compute *pipe, rn_vk_buffer *indirect, int format, int should_write) {
    enum { width = 8, height = 8, guard = 0xa5 };
    rn_vk_image *root = rn_vk_image_create_layout(vk, format, width, height, 1, 1, 2, 2, RN_IMAGE_2D_ARRAY);
    rn_vk_image *view = root ? rn_vk_image_view_range(vk, root, RN_VK_RGBA8_SRGB, NULL, 1, 1, 1, 1, RN_IMAGE_2D) : NULL;
    int ok = view != NULL;
    if (!ok) fprintf(stderr, "storage view setup failed for format %d\n", format);
    const rn_vk_arg arg = {.image = view};
    const uint32_t one[] = {1, 1, 1};
    const uint64_t proxies = rn_vk_store_proxies_made();
    for (int use_indirect = 0; ok && use_indirect < 2; use_indirect++) {
        for (unsigned level = 0; level < 2; level++) {
            for (unsigned layer = 0; layer < 2; layer++) {
                uint32_t extent[3];
                uint8_t *pixels = rn_vk_image_subresource(root, level, layer, extent);
                if (!pixels) { ok = 0; goto done; }
                memset(pixels, guard, (size_t)extent[0] * extent[1] * 4);
            }
        }
        rn_vk_image_host_wrote(root);
        const int rc = use_indirect ? rn_vk_dispatch_indirect(vk, pipe, &arg, NULL, one, indirect, 0)
                                    : rn_vk_dispatch(vk, pipe, &arg, NULL, one, NULL);
        if (rc != (should_write ? 0 : 6)) {
            const uint8_t *px = rn_vk_image_subresource(root, 1, 1, NULL);
            fprintf(stderr, "%s storage dispatch for format %d returned %d, pixel %u,%u,%u,%u\n",
                    use_indirect ? "indirect" : "direct", format, rc, px[0], px[1], px[2], px[3]);
            ok = 0;
            break;
        }
        const unsigned want[] = {reference_channel(0.25, 1), reference_channel(0.5, 1), reference_channel(0.75, 1), guard};
        for (unsigned level = 0; level < 2; level++) {
            for (unsigned layer = 0; layer < 2; layer++) {
                uint32_t extent[3];
                const uint8_t *pixels = rn_vk_image_subresource(root, level, layer, extent);
                for (size_t pixel = 0; pixel < (size_t)extent[0] * extent[1]; pixel++) {
                    for (unsigned channel = 0; channel < 4; channel++) {
                        const int written = should_write && level == 1 && layer == 1 && pixel == 0;
                        const int tolerance = written && channel < 3;
                        const int expected = written ? want[channel] : guard;
                        if (abs((int)pixels[pixel * 4 + channel] - expected) > tolerance) {
                            fprintf(stderr, "storage format %d, indirect %d, level %u, layer %u, pixel %zu, channel %u: got %u, expected %d\n",
                                    format, use_indirect, level, layer, pixel, channel, pixels[pixel * 4 + channel], expected);
                            ok = 0;
                            goto done;
                        }
                    }
                }
            }
        }
    }
    if (rn_vk_store_proxies_made() - proxies != (uint64_t)should_write) {
        fprintf(stderr, "unexpected number of storage proxies for format %d\n", format);
        ok = 0;
    }
done:
    if (view) rn_vk_image_destroy(vk, view);
    if (root) rn_vk_image_destroy(vk, root);
    return ok;
}

static int check_storage(rn_vk *vk, const char *shader_path) {
    uint32_t words[512];
    FILE *shader = fopen(shader_path, "rb");
    if (!shader) { perror(shader_path); return 0; }
    const size_t bytes = fread(words, 1, sizeof(words), shader);
    const int valid = feof(shader) && !ferror(shader) && bytes >= 20 && bytes % 4 == 0;
    fclose(shader);
    if (!valid) { fprintf(stderr, "%s: invalid storage shader size\n", shader_path); return 0; }

    const rn_vk_binding binding = {.kind = RN_VK_STORAGE_IMAGE, .count = 1};
    rn_vk_compute *pipe = rn_vk_compute_create(vk, words, bytes, 1, &binding, 0, 0);
    rn_vk_buffer *indirect = rn_vk_buffer_create(vk, 3 * sizeof(uint32_t));
    int ok = pipe && indirect;
    if (ok) {
        const uint32_t one[] = {1, 1, 1};
        memcpy(rn_vk_buffer_contents(indirect), one, sizeof(one));
        ok = check_storage_view(vk, pipe, indirect, RN_VK_RGBA8, 0);
        ok &= check_storage_view(vk, pipe, indirect, RN_VK_RGBA8_SRGB, 1);
    } else {
        fprintf(stderr, "storage dispatch setup failed\n");
    }
    if (indirect) rn_vk_buffer_destroy(vk, indirect);
    if (pipe) rn_vk_compute_destroy(vk, pipe);
    if (ok) puts("Storage view: direct and indirect sRGB conversion matched the CPU reference; other pixels, layers and mips preserved; incompatible view refused");
    return ok;
}

int main(int argc, char **argv) {
    const int ring = argc > 1 && strcmp(argv[1], "--descriptor-ring") == 0;
    if (ring && (argc != 3 || !*argv[2])) {
        fprintf(stderr, "usage: %s --descriptor-ring DIR\n", argv[0]);
        return 2;
    }
    const int storage = argc > 1 && strcmp(argv[1], "--storage") == 0;
    if (storage && argc != 4) {
        fprintf(stderr, "usage: %s --storage DIR storage.spv\n", argv[0]);
        return 2;
    }
    char error[256];
    rn_vk *vk = rn_vk_open(storage || ring ? argv[2] : argc > 1 ? argv[1] : NULL, error, sizeof(error));
    if (!vk) { fprintf(stderr, "%s\n", error); return 1; }
    if (storage || ring) {
        const int ok = ring ? descriptor_ring(vk) : check_storage(vk, argv[3]);
        rn_vk_close(vk);
        return !ok;
    }
    int ok = check_formats(vk, RN_VK_RGBA8, RN_VK_RGBA8, 0, 0, "RGBA UNORM");
    ok &= check_formats(vk, RN_VK_BGRA8, RN_VK_BGRA8, 1, 0, "BGRA UNORM");
    ok &= check_formats(vk, RN_VK_BGRA8_SRGB, RN_VK_BGRA8_SRGB, 1, 1, "BGRA sRGB");
    ok &= check_formats(vk, RN_VK_RGBA8, RN_VK_RGBA8_SRGB, 0, 1, "RGBA sRGB view of RGBA UNORM");
    ok &= check_formats(vk, RN_VK_BGRA8_SRGB, RN_VK_BGRA8, 1, 0, "BGRA UNORM view of BGRA sRGB");
    ok &= check_formats(vk, RN_VK_RGBA8, RN_VK_BGRA8_SRGB, 1, 1, "BGRA sRGB view of RGBA UNORM");
    ok &= check_conversion_and_blend(vk);
    rn_vk_close(vk);
    return !ok;
}
