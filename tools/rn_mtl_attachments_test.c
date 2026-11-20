#include "rn_vk.h"
#include "vk_draw_spv.h"
#include "rn_mtl_layer_spv.h"
#include <stdio.h>
#include <string.h>

static int render(rn_vk *vk, rn_vk_target *color, const rn_vk_depth_target *depth, const rn_vk_draw *draw) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 0;
    const int pass = rn_vk_render_pass_attachments(batch, color, color != NULL, depth, draw, draw != NULL);
    const int submit = rn_vk_render_batch_finish(batch);
    if (pass || submit) fprintf(stderr, "render pass %d, submission %d\n", pass, submit);
    return !pass && !submit;
}

static int interior(rn_vk_image *image, uint32_t want) {
    const uint32_t *pixels = rn_vk_image_staging(image);
    unsigned matching = 0;
    for (unsigned i = 0; i < 16 * 16; i++) matching += pixels[i] == want;
    return matching >= 16;
}

// Mix opaque and blended pipelines in the same pass, including when that
// pass loads color from an earlier pass in the same or a separate submission.
static int test_ordered_blend(rn_vk *vk) {
    enum { size = 16 };
    rn_vk_image *image = rn_vk_image_create(vk, RN_VK_BGRA8, size, size);
    rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3, .blend = {{.write_mask = 15}}};
    rn_vk_render *opaque = rn_vk_render_create(vk, &desc);
    desc.blend[0] = (rn_vk_blend){.enabled = 1, .src_rgb = 10, .dst_rgb = 11,
        .src_a = 1, .write_mask = 15};
    rn_vk_render *blended = rn_vk_render_create(vk, &desc);
    rn_vk_draw draws[2] = {
        {.pipe = opaque, .vertex_count = 3, .has_scissor = 1, .scissor = {0, 0, 4, size}},
        {.pipe = blended, .vertex_count = 3, .has_blend_color = 1, .blend_color = {0.5f, 0.5f, 0.5f, 0.5f}},
    };
    int ok = image && opaque && blended;
    uint32_t expected[size * size];
    for (unsigned mode = 0; mode < 3 && ok; mode++) {
        rn_vk_target color = {.image = image, .clear = 1, .color = {0, 0, 1, 1}};
        if (mode == 2 && !render(vk, &color, NULL, NULL)) { ok = 0; break; }
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
        if (!batch) { ok = 0; break; }
        const int setup = mode == 1 ? rn_vk_render_pass(batch, &color, 1, NULL, 0) : 0;
        color.clear = mode == 0;
        const int pass = setup ? setup : rn_vk_render_pass(batch, &color, 1, draws, 2);
        if (rn_vk_render_batch_finish(batch) || pass) { ok = 0; break; }
        const uint32_t *pixels = rn_vk_image_staging(image);
        if (!mode) {
            memcpy(expected, pixels, sizeof(expected));
            ok = interior(image, 0xffff0000) && interior(image, 0xff800080) && interior(image, 0xff0000ff);
        } else ok = memcmp(expected, pixels, sizeof(expected)) == 0;
    }
    rn_vk_render_destroy(vk, blended);
    rn_vk_render_destroy(vk, opaque);
    rn_vk_image_destroy(vk, image);
    if (ok) puts("Opaque and blended draws matched with clear, batched load and separate load");
    return ok;
}

int main(int argc, char **argv) {
    char error[256];
    rn_vk *vk = rn_vk_open(argc > 1 ? argv[1] : NULL, error, sizeof(error));
    if (!vk) { fprintf(stderr, "%s\n", error); return 1; }
    unsigned samples = rn_vk_supports_sample_count(vk, 4) ? 4 : 2;
    if (!rn_vk_supports_sample_count(vk, samples)) return 2;
    rn_vk_image *color = rn_vk_image_create_samples(vk, RN_VK_BGRA8, 16, 16, 1, samples);
    rn_vk_image *depth = rn_vk_image_create_samples(vk, RN_VK_DEPTH32_STENCIL8, 16, 16, 1, samples);
    rn_vk_image *resolved = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16);
    if (!color || !depth || !resolved) { fprintf(stderr, "%s\n", rn_vk_image_last_error()); return 3; }
    rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3, .samples = samples,
        .depth_stencil_format = RN_VK_DEPTH32_STENCIL8, .blend = {{.write_mask = 15}},
        .depth = {.depth_compare = 1, .depth_write = 1, .stencil_test = 1,
            .front = {.compare = 2, .read_mask = 255, .write_mask = 255, .pass = 3},
            .back = {.compare = 2, .read_mask = 255, .write_mask = 255, .pass = 3}}};
    rn_vk_render *pipe = rn_vk_render_create(vk, &desc);
    if (!pipe) return 4;
    rn_vk_target target = {.image = color, .clear = 1, .color = {0, 0, 1, 1}, .discard = 1, .resolve = resolved};
    rn_vk_depth_target ds = {.image = depth, .clear_depth = 1, .clear_stencil = 1, .depth = 0, .stencil = 7, .discard = 1};
    rn_vk_draw draw = {.pipe = pipe, .vertex_count = 3, .instance_count = 1, .stencil_ref = {7, 7}};
    if (!render(vk, &target, &ds, &draw) || !interior(resolved, 0xff0000ff) || interior(resolved, 0xffff0000)) return 5;
    ds.depth = 1;
    draw.stencil_ref[0] = draw.stencil_ref[1] = 6;
    if (!render(vk, &target, &ds, &draw) || !interior(resolved, 0xff0000ff) || interior(resolved, 0xffff0000)) return 6;
    draw.stencil_ref[0] = draw.stencil_ref[1] = 7;
    if (!render(vk, &target, &ds, &draw) || !interior(resolved, 0xffff0000)) return 7;
    ds.clear_stencil = 0;      // The preceding draw incremented stencil to 8.
    draw.stencil_ref[0] = draw.stencil_ref[1] = 8;
    rn_vk_buffer *indirect = rn_vk_buffer_create(vk, 24);
    rn_vk_buffer *indices = rn_vk_buffer_create(vk, 6);
    if (!indirect || !indices) return 9;
    const uint32_t args[5] = {3, 1, 0, 0, 0};
    memcpy((uint8_t *)rn_vk_buffer_contents(indirect) + 4, args, sizeof(args));
    draw.indirect_buffer = indirect;
    draw.indirect_offset = 4;
    if (!render(vk, &target, &ds, &draw) || !interior(resolved, 0xffff0000)) return 8;
    const uint16_t elements[3] = {0, 1, 2};
    memcpy(rn_vk_buffer_contents(indices), elements, sizeof(elements));
    draw.index_buffer = indices;
    draw.stencil_ref[0] = draw.stencil_ref[1] = 9;
    if (!render(vk, &target, &ds, &draw) || !interior(resolved, 0xffff0000)) return 10;
    rn_vk_buffer_destroy(vk, indices);
    rn_vk_buffer_destroy(vk, indirect);
    rn_vk_render_destroy(vk, pipe);
    rn_vk_image_destroy(vk, color);
    rn_vk_image_destroy(vk, depth);
    rn_vk_image_destroy(vk, resolved);
    printf("%ux MSAA resolve, depth/stencil tests, indirect and indexed indirect draws passed\n", samples);

    rn_vk_image *layers = rn_vk_image_create_layout(vk, RN_VK_BGRA8, 8, 8, 1, 1, 1, 3, RN_IMAGE_2D_ARRAY);
    desc.vs = layered_vert_spv;
    desc.vs_bytes = sizeof(layered_vert_spv);
    desc.depth_stencil_format = 0;
    desc.depth = (rn_vk_depth_state){0};
    desc.samples = 1;
    pipe = rn_vk_render_create(vk, &desc);
    if (!layers || !pipe) return 11;
    target = (rn_vk_target){.image = layers, .clear = 1, .color = {0, 0, 1, 1}};
    draw = (rn_vk_draw){.pipe = pipe, .vertex_count = 3, .instance_count = 1};
    if (!render(vk, &target, NULL, &draw)) return 12;
    for (unsigned slice = 0; slice < 3; slice++) {
        const uint32_t *p = rn_vk_image_subresource(layers, 0, slice, NULL);
        const uint32_t expected = slice == 1 ? 0xffff0000 : 0xff0000ff;
        for (unsigned i = 0; i < 64; i++) if (p[i] != expected) return 13;
    }
    puts("Vertex shader selected only layer 1 of three framebuffer layers");
    rn_vk_image *first = rn_vk_image_view_range(vk, layers, RN_VK_BGRA8, NULL, 0, 1, 0, 1, RN_IMAGE_2D);
    rn_vk_image *third = rn_vk_image_view_range(vk, layers, RN_VK_BGRA8, NULL, 0, 1, 2, 1, RN_IMAGE_2D);
    rn_vk_render_batch *batch = first && third ? rn_vk_render_batch_begin(vk) : NULL;
    if (!batch) return 14;
    target = (rn_vk_target){.image = first, .clear = 1, .color = {1, 1, 1, 1}};
    int pass = rn_vk_render_pass(batch, &target, 1, NULL, 0);
    target.image = third;
    target.color[0] = target.color[2] = 0;
    pass |= rn_vk_render_pass(batch, &target, 1, NULL, 0);
    if (rn_vk_render_batch_finish(batch) || pass) return 15;
    for (unsigned slice = 0; slice < 3; slice++) {
        const uint32_t *p = rn_vk_image_subresource(layers, 0, slice, NULL);
        const uint32_t expected[] = {0xffffffff, 0xffff0000, 0xff00ff00};
        for (unsigned i = 0; i < 64; i++) if (p[i] != expected[slice]) return 16;
    }
    puts("Two passes preserved output through one backing-image readback");
    rn_vk_image_destroy(vk, third);
    rn_vk_image_destroy(vk, first);
    rn_vk_render_destroy(vk, pipe);

    rn_vk_image *layerDepth = rn_vk_image_create_layout(vk, RN_VK_DEPTH32, 8, 8, 1, 1, 1, 3, RN_IMAGE_2D_ARRAY);
    desc.depth_stencil_format = RN_VK_DEPTH32;
    desc.depth.depth_compare = 1;
    pipe = rn_vk_render_create(vk, &desc);
    if (!layerDepth || !pipe) return 17;
    target = (rn_vk_target){.image = layers, .clear = 1, .color = {0, 0, 1, 1}};
    ds = (rn_vk_depth_target){.image = layerDepth, .clear_depth = 1, .depth = 0.500001f, .discard = 1};
    draw = (rn_vk_draw){.pipe = pipe, .vertex_count = 3, .instance_count = 1, .depth_bias = {1024, 0, 0}};
    if (!render(vk, &target, &ds, &draw)) return 18;
    const uint32_t *biased = rn_vk_image_subresource(layers, 0, 1, NULL);
    if (!biased || *biased != 0xff0000ff) return 19;
    batch = rn_vk_render_batch_begin(vk);
    if (!batch) return 20;
    rn_vk_draw draws[2] = {draw, draw};
    draws[1].depth_bias[0] = 0;
    draws[1].barrier_before = 1;
    pass = rn_vk_render_pass_attachments(batch, &target, 1, &ds, draws, 2);
    if (rn_vk_render_batch_finish(batch) || pass || *biased != 0xffff0000) return 21;
    puts("Depth bias and the explicit barrier between draws passed");
    rn_vk_render_destroy(vk, pipe);
    rn_vk_image_destroy(vk, layerDepth);
    rn_vk_image_destroy(vk, layers);
    const int blendOK = test_ordered_blend(vk);
    rn_vk_close(vk);
    return blendOK ? 0 : 22;
}
