#include "rn_vk.h"
#include "vk_draw_spv.h"
#include "rn_mtl_layer_spv.h"
#include "rn_mtl_color_spv.h"
#include "metal_swiftshader_guard.h"
#include <stdio.h>
#include <stdlib.h>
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

// Model one antialiased edge on a retained target, not a trace of WindowServer.
// The red triangle covers the entire test strip after the Metal viewport flip.
// In the deliberately mismatched control, x >= 88 must accumulate subtraction:
// a driver that clears every LOAD to hide overdraw would break this case.
static int test_caret_damage(rn_vk *vk) {
    enum { width = 640, height = 56, frames = 6, background = 179, edge = 13 };
    enum { CLEAR, MATCHED, NARROW_RESTORE, LOAD_ONLY };
    rn_vk_image *image = rn_vk_image_create(vk, RN_VK_BGRA8, width, height);
    rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3,
        .blend = {{.enabled = 1, .src_rgb = 10, .src_a = 1, .write_mask = 1}}}; // constant color, red only
    rn_vk_render *restore = rn_vk_render_create(vk, &desc);
    desc.blend[0].op_rgb = 2; // reverse subtract
    desc.blend[0].dst_rgb = 1;
    rn_vk_render *subtract = rn_vk_render_create(vk, &desc);
    rn_vk_draw draws[] = {
        {.pipe = restore, .vertex_count = 3, .instance_count = 1, .has_scissor = 1, .scissor = {59, 22, 164, 20},
         .has_blend_color = 1, .blend_color = {background / 255.f}},
        {.pipe = subtract, .vertex_count = 3, .instance_count = 1, .has_scissor = 1, .scissor = {59, 22, 164, 20},
         .has_blend_color = 1, .blend_color = {edge / 255.f}},
    };
    int ok = image && restore && subtract;
    for (int mode = CLEAR; ok && mode <= LOAD_ONLY; mode++) {
        const int first = mode == MATCHED || mode == NARROW_RESTORE ? 0 : 1;
        draws[0].scissor[2] = mode == NARROW_RESTORE ? 29 : 164;
        for (int frame = 0; ok && frame < frames; frame++) {
            const rn_vk_target target = {.image = image, .clear = !frame || mode == CLEAR,
                .color = {background / 255.f, background / 255.f, background / 255.f, 1}};
            rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
            if (!batch) { ok = 0; break; }
            if (rn_vk_render_pass(batch, &target, 1, draws + first, 2 - first)) {
                rn_vk_render_batch_abort(batch);
                ok = 0;
                break;
            }
            if (rn_vk_render_batch_finish(batch)) { ok = 0; break; }
            const uint8_t *pixels = rn_vk_image_staging(image);
            if (!pixels) { ok = 0; break; }
            for (int y = 0; ok && y < height; y++) for (int x = 0; x < width; x++) {
                const int inside = x >= 59 && x < 223 && y >= 22 && y < 42;
                const int accumulates = mode == LOAD_ONLY || (mode == NARROW_RESTORE && x >= 88);
                const int red = background - (inside ? edge * (accumulates ? frame + 1 : 1) : 0);
                const uint8_t *p = pixels + 4 * (y * width + x);
                if (p[0] != background || p[1] != background || p[2] != red || p[3] != 255) {
                    fprintf(stderr, "caret damage: mode %d frame %d (%d,%d) BGRA %u/%u/%u/%u, expected 179/179/%d/255\n",
                            mode, frame, x, y, p[0], p[1], p[2], p[3], red);
                    ok = 0;
                    break;
                }
            }
        }
    }
    if (subtract) rn_vk_render_destroy(vk, subtract);
    if (restore) rn_vk_render_destroy(vk, restore);
    if (image) rn_vk_image_destroy(vk, image);
    if (ok) puts("Caret damage: clear, matched restore, narrow restore and retained subtraction passed");
    return ok;
}

// The desktop trace has consecutive draws sampling their own LOAD attachment.
// Reuse the color fixture's chroma fetch at floor(gl_FragCoord / 2) to make
// overlapping reads observable. A snapshot must be fresh for EACH draw, even
// with identical descriptors. This is a synthetic shader, not Apple's shader.
static int test_caret_feedback(rn_vk *vk) {
    enum { width = 720, height = 136, background = 179, edge = 13 };
    const rn_vk_binding binds[] = {{.binding = 0, .kind = RN_VK_SAMPLED_IMAGE},
        {.binding = 1, .kind = RN_VK_SAMPLED_IMAGE}, {.binding = 2, .kind = RN_VK_BUFFER}};
    const rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)rn_mtl_color_frag_spv, .fs_bytes = sizeof(rn_mtl_color_frag_spv),
        .fbinds = binds, .nfbind = 3, .ntargets = 1, .target_formats = {RN_VK_BGRA8},
        .topology = 3, .blend = {{.write_mask = 15}}};
    const float params[12] = {0, edge, 0, 1.f / 255.f, 1, 1, 0, 1};
    rn_vk_image *image = rn_vk_image_create(vk, RN_VK_BGRA8, width, height);
    rn_vk_render *pipe = rn_vk_render_create(vk, &desc);
    rn_vk_buffer *constants = rn_vk_buffer_create_initialized(vk, sizeof(params), params);
    const rn_vk_arg args[] = {{.image = image}, {.image = image}, {.buffer = constants}};
    enum { outside = 97 };
    const rn_vk_target clear = {.image = image, .clear = 1,
        .color = {background / 255.f, background / 255.f, background / 255.f, 1}};
    const rn_vk_target previous = {.image = image, .clear = 1,
        .color = {outside / 255.f, outside / 255.f, outside / 255.f, 1}};
    const rn_vk_draw draw = {.pipe = pipe, .fargs = args, .vertex_count = 3, .instance_count = 1,
        .has_viewport = 1, .viewport = {0, -3 * height, 4 * width, 4 * height, 0, 1},
        .has_scissor = 1, .scissor = {53, 9, 170, 41}};
    // QuartzCore also clears an intermediate, draws its background, then
    // samples the result. Clear to cyan and supply red in the first draw so
    // copying immediately after the clear cannot produce the expected grey.
    const rn_vk_render_desc fillDesc = {.vs = desc.vs, .vs_bytes = desc.vs_bytes,
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3,
        .blend = {{.enabled = 1, .src_rgb = 10, .src_a = 1, .write_mask = 1}}};
    rn_vk_render *fill = rn_vk_render_create(vk, &fillDesc);
    rn_vk_draw draws[] = {draw, draw, draw, draw};
    draws[0].pipe = fill;
    draws[0].fargs = NULL;
    draws[0].has_scissor = 0;
    draws[0].has_blend_color = 1;
    draws[0].blend_color[0] = background / 255.f;
    int ok = image && pipe && constants && fill;
    enum { SINGLE, CONSECUTIVE, SPLIT, PARTIAL, AFTER_CLEAR };
    for (unsigned mode = SINGLE; ok && mode <= AFTER_CLEAR; mode++) {
        const int partial = mode == PARTIAL || mode == AFTER_CLEAR;
        const int afterClear = mode == AFTER_CLEAR;
        const rn_vk_target target = {.image = image, .area_w = partial ? 640 : 0, .area_h = partial ? 56 : 0,
            .clear = afterClear, .color = {0, background / 255.f, background / 255.f, 1}};
        const unsigned count = mode == SINGLE || afterClear ? 1 : 3;
        const unsigned first = mode == SPLIT ? 1 : count;
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
        if (!batch) { ok = 0; break; }
        if (rn_vk_render_pass(batch, afterClear ? &previous : &clear, 1, NULL, 0) ||
            rn_vk_render_pass(batch, &target, 1, afterClear ? draws : draws + 1, first + afterClear) ||
            (first < count && rn_vk_render_pass(batch, &target, 1, draws + 1 + first, count - first))) {
            rn_vk_render_batch_abort(batch);
            ok = 0;
            break;
        }
        if (rn_vk_render_batch_finish(batch)) { ok = 0; break; }
        const uint8_t *pixels = rn_vk_image_staging(image);
        if (!pixels) { ok = 0; break; }
        for (int y = 0; ok && y < height; y++) for (int x = 0; x < width; x++) {
            int value = afterClear && (x >= 640 || y >= 56) ? outside : background;
            int sx = x, sy = y;
            for (unsigned d = 0; d < count && sx >= 53 && sx < 223 && sy >= 9 && sy < 50; d++) {
                value -= edge;
                sx /= 2;
                sy /= 2;
            }
            const uint8_t *p = pixels + 4 * (y * width + x);
            if (p[0] != value || p[1] != value || p[2] != value || p[3] != 255) {
                fprintf(stderr, "caret feedback mode %u (%d,%d) BGRA %u/%u/%u/%u expected %d/%d/%d/255\n",
                        mode, x, y, p[0], p[1], p[2], p[3], value, value, value);
                ok = 0;
                break;
            }
        }
    }
    if (fill) rn_vk_render_destroy(vk, fill);
    if (constants) rn_vk_buffer_destroy(vk, constants);
    if (pipe) rn_vk_render_destroy(vk, pipe);
    if (image) rn_vk_image_destroy(vk, image);
    if (ok) puts("Caret feedback: overlapping reads, consecutive draws, split passes, partial area and pre-clear passed");
    return ok;
}

// Visibility results (occlusion queries) on the CPU ICD only: counting, boolean, disabled draws, guard words, and the passes that must be refused before anything is recorded.
// The vertex shader draws the triangle (-1,-1), (1,-1), (-1,1); the pipeline flips the viewport as Metal does, so the scissor {1,12,2,2} lies inside the triangle and {13,1,2,2} outside.
static uint64_t *visibility_slots(rn_vk_buffer *b) { return rn_vk_buffer_contents(b); }

static int visibility_pass(rn_vk *vk, rn_vk_target *color, rn_vk_buffer *buffer, const rn_vk_draw *draws, unsigned nd, int expectRefused) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) { fprintf(stderr, "visibility: no render batch\n"); return 0; }
    rn_vk_pass_extra extra = {.visibility_buffer = buffer};
    const int pass = rn_vk_render_pass_ex(batch, color, 1, NULL, buffer ? &extra : NULL, draws, nd);
    if (expectRefused) {
        rn_vk_render_batch_abort(batch);
        if (!pass) fprintf(stderr, "visibility: a pass that must be refused was accepted\n");
        return pass != 0;
    }
    const int submit = pass ? 0 : rn_vk_render_batch_finish(batch);
    if (pass) rn_vk_render_batch_abort(batch);
    if (pass || submit) fprintf(stderr, "visibility pass %d, submission %d\n", pass, submit);
    return !pass && !submit;
}

static int test_visibility(rn_vk *vk) {
    if (!rn_vk_supports_occlusion_query(vk)) {
        fprintf(stderr, "unsupported: this device has no precise occlusion queries; the visibility test cannot pass\n");
        return 0;
    }
    enum { slots = 8 };
    const uint64_t sentinel = 0xDEADBEEFDEADBEEFull;
    rn_vk_image *image = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16);
    rn_vk_buffer *buffer = rn_vk_buffer_create(vk, slots * 8);
    rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3, .blend = {{.write_mask = 15}}};
    rn_vk_render *pipe = rn_vk_render_create(vk, &desc);
    uint64_t *v = buffer ? visibility_slots(buffer) : NULL;
    if (!image || !buffer || !pipe || !v || rn_vk_buffer_length(buffer) != slots * 8) {
        fprintf(stderr, "visibility setup failed\n");
        if (buffer) rn_vk_buffer_destroy(vk, buffer);
        if (pipe) rn_vk_render_destroy(vk, pipe);
        if (image) rn_vk_image_destroy(vk, image);
        return 0;
    }
    const uint32_t inside[4] = {1, 12, 2, 2}, outside[4] = {13, 1, 2, 2};
    rn_vk_target color = {.image = image, .clear = 1, .color = {0, 0, 1, 1}};
    int ok = 1;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "visibility check failed at line %d: %s\n", __LINE__, #c); ok = 0; } } while (0)
#define DRAW(m, off, box) {.pipe = pipe, .vertex_count = 3, .instance_count = 1, .has_scissor = 1, .scissor = {(box)[0], (box)[1], (box)[2], (box)[3]}, .visibility_mode = (m), .visibility_offset = (off)}
    for (unsigned i = 0; i < slots; i++) v[i] = sentinel;

    const rn_vk_draw counting[3] = {DRAW(2, 8, inside), DRAW(2, 8, inside), DRAW(0, 0, inside)};
    CHECK(visibility_pass(vk, &color, buffer, counting, 3, 0));
    CHECK(v[1] == 8);
    const rn_vk_draw mixed[3] = {DRAW(1, 16, outside), DRAW(1, 24, inside), DRAW(2, 32, outside)};
    CHECK(visibility_pass(vk, &color, buffer, mixed, 3, 0));
    CHECK(v[1] == 8 && v[2] == 0 && v[3] != 0 && v[4] == 0);
    CHECK(v[0] == sentinel && v[5] == sentinel && v[6] == sentinel && v[7] == sentinel);

    // Refused before recording: nothing is submitted, the buffer keeps its words, and the batch machinery stays usable.
    for (unsigned i = 0; i < slots; i++) v[i] = sentinel;
    const rn_vk_draw one[1] = {DRAW(2, 8, inside)};
    CHECK(visibility_pass(vk, &color, NULL, one, 1, 1));                                    // no buffer
    const rn_vk_draw atEnd[1] = {DRAW(2, slots * 8, inside)};
    CHECK(visibility_pass(vk, &color, buffer, atEnd, 1, 1));                                // the first word past the logical end
    const rn_vk_draw wrap[1] = {DRAW(2, UINT64_MAX - 7, inside)};
    CHECK(visibility_pass(vk, &color, buffer, wrap, 1, 1));                                 // offset that would overflow an addition
    const rn_vk_draw misaligned[1] = {DRAW(2, 12, inside)};
    CHECK(visibility_pass(vk, &color, buffer, misaligned, 1, 1));
    const rn_vk_draw badMode[1] = {DRAW(3, 8, inside)};
    CHECK(visibility_pass(vk, &color, buffer, badMode, 1, 1));
    rn_vk_draw split[2] = {DRAW(2, 8, inside), DRAW(2, 8, inside)};
    split[1].barrier_before = 1;
    CHECK(visibility_pass(vk, &color, buffer, split, 2, 1));                                // a run the pass would split
    const rn_vk_draw repeated[3] = {DRAW(2, 8, inside), DRAW(0, 0, inside), DRAW(2, 8, inside)};
    CHECK(visibility_pass(vk, &color, buffer, repeated, 3, 1));                             // two runs at one offset
    for (unsigned i = 0; i < slots; i++) CHECK(v[i] == sentinel);
    CHECK(visibility_pass(vk, &color, buffer, counting, 3, 0) && v[1] == 8);                // still usable
    const rn_vk_draw lastWord[1] = {DRAW(2, (slots - 1) * 8, inside)};
    CHECK(visibility_pass(vk, &color, buffer, lastWord, 1, 0) && v[7] == 4);                // the last valid word of the logical length
    for (unsigned i = 0; i < slots; i++) v[i] = sentinel;
    v[2] = UINT32_MAX - 2ull;
    v[5] = UINT64_MAX - 2ull;
    rn_vk_draw reset[] = {
        DRAW(2, 8, inside), DRAW(2, 8, inside), DRAW(0, 0, inside),
        DRAW(1, 32, inside), DRAW(2, 8, inside), DRAW(1, 24, outside),
    };
    reset[1].barrier_before = 1;
    const rn_vk_draw accumulate[] = {
        DRAW(1, 32, outside), DRAW(2, 16, inside), DRAW(1, 24, inside), DRAW(2, 40, inside),
        DRAW(1, 24, outside), DRAW(2, 8, inside),
    };
    const rn_vk_pass_extra resetExtra = {.visibility_buffer = buffer, .visibility_policy = RN_VK_VISIBILITY_RESET};
    const rn_vk_pass_extra accumExtra = {.visibility_buffer = buffer, .visibility_policy = RN_VK_VISIBILITY_ACCUMULATE};
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    CHECK(batch);
    if (batch) {
        const int rc = rn_vk_render_pass_ex(batch, &color, 1, NULL, &resetExtra, reset, sizeof(reset) / sizeof(*reset)) ||
            rn_vk_render_pass_ex(batch, &color, 1, NULL, &accumExtra, accumulate, sizeof(accumulate) / sizeof(*accumulate));
        CHECK(!rc);
        if (rc) rn_vk_render_batch_abort(batch);
        else CHECK(!rn_vk_render_batch_finish(batch));
    }
    CHECK(v[1] == 16 && v[2] == 0x100000001ull && v[3] == 1 && v[4] == 1 && v[5] == 1);
    CHECK(v[0] == sentinel && v[6] == sentinel && v[7] == sentinel);

    // Reusing the buffer across submissions retains prior results in
    // accumulate mode, and reset overwrites only the queried slots.
    batch = rn_vk_render_batch_begin(vk);
    CHECK(batch);
    if (batch) {
        const int rc = rn_vk_render_pass_ex(batch, &color, 1, NULL, &accumExtra, one, 1);
        CHECK(!rc);
        if (rc) rn_vk_render_batch_abort(batch);
        else CHECK(!rn_vk_render_batch_finish(batch));
    }
    CHECK(v[1] == 20 && v[2] == 0x100000001ull);
    batch = rn_vk_render_batch_begin(vk);
    CHECK(batch);
    if (batch) {
        const int rc = rn_vk_render_pass_ex(batch, &color, 1, NULL, &resetExtra, one, 1);
        CHECK(!rc);
        if (rc) rn_vk_render_batch_abort(batch);
        else CHECK(!rn_vk_render_batch_finish(batch));
    }
    CHECK(v[1] == 4 && v[2] == 0x100000001ull && v[0] == sentinel);

    // Exercise more than one reduction workgroup and an initially private
    // result buffer, with the same offsets accumulated twice on the GPU.
    enum { wide = 70 };
    rn_vk_buffer *privateResults = rn_vk_buffer_create_private(vk, sizeof(uint64_t[wide + 1]));
    rn_vk_buffer *readback = rn_vk_buffer_create(vk, sizeof(uint64_t[wide + 1]));
    uint64_t *words = rn_vk_buffer_contents(readback);
    CHECK(privateResults && words);
    if (privateResults && words) {
        rn_vk_draw wideDraws[wide];
        for (unsigned i = 0; i < wide; i++) wideDraws[i] = (rn_vk_draw)DRAW(2, 8u * (wide - 1u - i), inside);
        const rn_vk_pass_extra extra = {
            .visibility_buffer = privateResults, .visibility_policy = RN_VK_VISIBILITY_ACCUMULATE,
        };
        batch = rn_vk_render_batch_begin(vk);
        CHECK(batch);
        if (batch) {
            const int rc = rn_vk_render_pass_ex(batch, &color, 1, NULL, &extra, wideDraws, wide) ||
                rn_vk_render_pass_ex(batch, &color, 1, NULL, &extra, wideDraws, wide) ||
                rn_vk_render_batch_copy_buffer(batch, privateResults, 0, readback, 0, sizeof(uint64_t[wide + 1])) <= 0;
            CHECK(!rc);
            if (rc) rn_vk_render_batch_abort(batch);
            else CHECK(!rn_vk_render_batch_finish(batch));
        }
        for (unsigned i = 0; i < wide; i++) CHECK(words[i] == 8);
        CHECK(words[wide] == 0);
    }
    if (readback) rn_vk_buffer_destroy(vk, readback);
    if (privateResults) rn_vk_buffer_destroy(vk, privateResults);
#undef DRAW
#undef CHECK
    rn_vk_buffer_destroy(vk, buffer);
    rn_vk_render_destroy(vk, pipe);
    rn_vk_image_destroy(vk, image);
    if (ok) puts("Visibility: exact counts, booleans, split groups, GPU accumulation, 64-bit carry and wrap, guards and legacy refusals");
    return ok;
}

// Framebuffer fetch (Vulkan backend evidence only: no Metal entry point and no AIR is involved, and there is no ordering guarantee inside one draw): colour target 2 is read through the
// input attachment set by a fragment shader that writes targets 0 and 2, between plain draws, with a hole at slot 1. Needs RN_MTL_FRAMEBUFFER_FETCH=1 in the environment.
static int fetch_pass(rn_vk *vk, rn_vk_target *targets, const rn_vk_draw *draws, unsigned nd, int expectRefused) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) { fprintf(stderr, "fetch: no render batch\n"); return 0; }
    const int pass = rn_vk_render_pass_attachments(batch, targets, 3, NULL, draws, nd);
    if (expectRefused) {
        rn_vk_render_batch_abort(batch);
        if (!pass) fprintf(stderr, "fetch: a pass that must be refused was accepted\n");
        return pass != 0;
    }
    if (pass) { rn_vk_render_batch_abort(batch); fprintf(stderr, "fetch pass %d\n", pass); return 0; }
    const int submit = rn_vk_render_batch_finish(batch);
    if (submit) fprintf(stderr, "fetch submission %d\n", submit);
    return !submit;
}

static int fetch_compare(const char *what, rn_vk_image *image, uint32_t outside, uint32_t inside) {
    const uint32_t *p = rn_vk_image_staging(image);
    if (!p) { fprintf(stderr, "%s: no staging copy\n", what); return 0; }
    int bad = 0;
    for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) {
        const uint32_t want = (x >= 1 && x <= 2 && y >= 12 && y <= 13) ? inside : outside;
        if (p[y * 16 + x] != want) {
            if (!bad) fprintf(stderr, "%s: pixel (%u,%u) is %08x, want %08x\n", what, x, y, p[y * 16 + x], want);
            bad++;
        }
    }
    return !bad;
}

static uint32_t *read_spv(const char *path, size_t *length) {
    FILE *f = fopen(path, "rb");
    uint32_t *spv = NULL;
    long bytes = 0;
    if (f) { fseek(f, 0, SEEK_END); bytes = ftell(f); fseek(f, 0, SEEK_SET); }
    if (!f || bytes <= 0 || bytes % 4 || !(spv = malloc((size_t)bytes)) || fread(spv, 1, (size_t)bytes, f) != (size_t)bytes) {
        fprintf(stderr, "cannot read %s\n", path);
        if (f) fclose(f);
        free(spv);
        return NULL;
    }
    fclose(f);
    *length = (size_t)bytes;
    return spv;
}

// Reproduce the two observed groupings of four indexed LOAD draws. Vary only
// the source texel: sampling in place can hide a missing feedback snapshot.
// Use synthetic vertices, masks and a regular image; test_caret_surface covers
// the separate Metal/IOSurface handoff. Never run this workload on the card.
static int test_caret_field(rn_vk *vk, char **paths) {
    enum { width = 720, height = 136, background = 179 };
    const uint16_t indices[] = {0,1,2, 1,3,2, 4,5,6, 5,7,6, 8,9,10, 9,11,10, 12,13,14, 13,15,14, 16,17,18, 17,19,18};
    const int32_t offsets[] = {0, 1, 16};
    rn_vk_render *pipes[3] = {0}; // copy, sample at binding 1, sample at binding 2
    size_t vsBytes;
    uint32_t *vs = read_spv(paths[0], &vsBytes);
    if (!vs) return 0;
    rn_vk_buffer *ib = rn_vk_buffer_create_initialized(vk, sizeof(indices), indices);
    rn_vk_image *field = rn_vk_image_create(vk, RN_VK_BGRA8, width, height);
    rn_vk_image *aux[] = {rn_vk_image_create(vk, RN_VK_RGBA16F, 768, 192), rn_vk_image_create(vk, RN_VK_BGRA8, 29, 28),
                          rn_vk_image_create(vk, RN_VK_BGRA8, 1920, 64), rn_vk_image_create(vk, RN_VK_BGRA8, 128, 128)};
    int ok = ib && field && aux[0] && aux[1] && aux[2] && aux[3];
    for (unsigned i = 0; ok && i < 3; i++) {
        size_t fsBytes;
        uint32_t *fs = read_spv(paths[i + 1], &fsBytes);
        if (!fs) { ok = 0; break; }
        const rn_vk_binding binds[] = {{.binding = 0, .kind = RN_VK_BUFFER},
            {.binding = i ? i : 1, .kind = RN_VK_SAMPLED_IMAGE}, {.binding = i + 1, .kind = RN_VK_SAMPLED_IMAGE}};
        const rn_vk_render_desc desc = {.vs = vs, .vs_bytes = vsBytes, .fs = fs, .fs_bytes = fsBytes,
            .fbinds = i ? binds : binds + 1, .nfbind = i ? 3 : 1, .ntargets = 1, .target_formats = {RN_VK_BGRA8},
            .topology = 3, .blend = {{.write_mask = 15}}};
        pipes[i] = rn_vk_render_create(vk, &desc);
        free(fs);
        ok = pipes[i] != NULL;
    }
    free(vs);
    const rn_vk_target load = {.image = field}, copy = {.image = aux[3], .area_w = 91, .area_h = 63, .load_dont_care = 1};
    const rn_vk_target clear = {.image = field, .clear = 1, .color = {background / 255.f, background / 255.f, background / 255.f, 1}};
    const rn_vk_arg src = {.image = field};
    const rn_vk_draw capture = {.pipe = pipes[0], .fargs = &src, .index_buffer = ib, .index_offset = 6 * sizeof(uint16_t),
        .vertex_count = 24, .instance_count = 1, .has_viewport = 1, .viewport = {0, 0, 128, 128, 0, 1}};
    for (unsigned mode = 0; ok && mode < sizeof(offsets) / sizeof(offsets[0]); mode++) {
        const int dx = offsets[mode];
        rn_vk_buffer *params = rn_vk_buffer_create_initialized(vk, sizeof(offsets[mode]), &offsets[mode]);
        if (!params) { ok = 0; break; }
        rn_vk_arg args[4][3] = {0};
        rn_vk_draw draws[4];
        for (unsigned d = 0; d < 4; d++) {
            const int clipped = d == 0 || d == 3;
            args[d][0].buffer = params;
            args[d][1].image = field;
            args[d][2].image = aux[d];
            draws[d] = (rn_vk_draw){.pipe = pipes[clipped ? 2 : 1], .fargs = args[d], .index_buffer = ib,
                .index_offset = d == 3 ? 6 * sizeof(uint16_t) : 0, .vertex_count = d == 3 ? 24 : 6, .instance_count = 1,
                .has_scissor = 1, .scissor = {0, 0, clipped ? 640 : width, clipped ? 56 : height}};
        }
        for (int split = 0; ok && split <= 1; split++) {
            rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
            if (!batch) { ok = 0; break; }
            for (unsigned i = 0; ok && i < 3; i++) {
                const rn_vk_target fill = {.image = aux[i], .clear = 1, .color = {(i + 1) / 5.f, 0, 0, 1}};
                ok = !rn_vk_render_pass(batch, &fill, 1, NULL, 0);
            }
            if (!ok || rn_vk_render_pass(batch, &clear, 1, NULL, 0) || rn_vk_render_pass(batch, &load, 1, draws, 1) ||
                rn_vk_render_pass(batch, &copy, 1, &capture, 1) ||
                (split && rn_vk_render_pass(batch, &load, 1, draws + 1, 1)) ||
                rn_vk_render_pass(batch, &load, 1, draws + 1 + split, 3 - split)) {
                rn_vk_render_batch_abort(batch);
                ok = 0;
                break;
            }
            if (rn_vk_render_batch_finish(batch)) { ok = 0; break; }
            const uint8_t *mask = rn_vk_image_staging(aux[3]), *pixels = rn_vk_image_staging(field);
            if (!mask || !pixels || mask[2] != background - 1) { ok = 0; break; }
            // Walk backwards through the draws, respecting each destination scissor.
            // The final mask is the copy of (0,0) after draw 0, not a fourth constant.
            const int weights[] = {1, 2, 3, (5 * (background - 1) + 127) / 255};
            for (int y = 0; ok && y < height; y++) for (int x = 0; x < width; x++) {
                int value = background, q = x;
                for (int d = 3; d >= 0; d--) {
                    if ((d == 0 || d == 3) && (q >= 640 || y >= 56)) continue;
                    value -= weights[d] + (q >= 53 && q < 223 && y >= 9 && y < 50 ? 13 : 0);
                    q = q > dx ? q - dx : 0;
                }
                const uint8_t *p = pixels + 4 * (y * width + x);
                if (p[0] != value || p[1] != value || p[2] != value || p[3] != 255) {
                    fprintf(stderr, "caret field dx=%d split=%d (%d,%d) BGRA %u/%u/%u/%u expected %d/%d/%d/255\n",
                            dx, split, x, y, p[0], p[1], p[2], p[3], value, value, value);
                    ok = 0;
                    break;
                }
            }
        }
        rn_vk_buffer_destroy(vk, params);
    }
    for (unsigned i = 0; i < 3; i++) if (pipes[i]) rn_vk_render_destroy(vk, pipes[i]);
    for (unsigned i = 0; i < 4; i++) if (aux[i]) rn_vk_image_destroy(vk, aux[i]);
    if (field) rn_vk_image_destroy(vk, field);
    if (ib) rn_vk_buffer_destroy(vk, ib);
    if (ok) puts("Caret field: indexed 1+3 and 1+1+2, same texel and offsets 1/16 passed");
    else fprintf(stderr, "caret field failed: %s\n", rn_vk_last_error(vk));
    return ok;
}

static int test_fetch(rn_vk *vk, const char *spvPath) {
    const char *gate = getenv("RN_MTL_FRAMEBUFFER_FETCH");
    if (!gate || !strcmp(gate, "0")) { fprintf(stderr, "unsupported: RN_MTL_FRAMEBUFFER_FETCH is not set\n"); return 0; }
    size_t bytes;
    uint32_t *spv = read_spv(spvPath, &bytes);
    if (!spv) return 0;
    int ok = 1;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "fetch check failed at line %d: %s\n", __LINE__, #c); ok = 0; } } while (0)
    rn_vk_image *c0 = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16), *c2 = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16);
    rn_vk_render_desc plain = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 3, .target_formats = {RN_VK_BGRA8, 0, RN_VK_BGRA8}, .topology = 3,
        .blend = {[0] = {.write_mask = 15}, [2] = {.write_mask = 0}}};   // the plain shader writes target 0 only and leaves target 2 alone
    rn_vk_render *plainPipe = rn_vk_render_create(vk, &plain);
    const rn_vk_binding input = {.binding = 5, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 2};
    rn_vk_render_desc fetch = plain;
    fetch.fs = spv; fetch.fs_bytes = (size_t)bytes;
    fetch.nfbind = 1; fetch.fbinds = &input;
    fetch.blend[2] = (rn_vk_blend){.write_mask = 15};
    rn_vk_render *fetchPipe = rn_vk_render_create(vk, &fetch);
    rn_vk_binding hole = input;
    hole.input_attachment_index = 1;                                   // the hole of the sparse targets
    fetch.fbinds = &hole;
    CHECK(!rn_vk_render_create(vk, &fetch));
    hole.input_attachment_index = 3;                                   // beyond the targets
    CHECK(!rn_vk_render_create(vk, &fetch));
    if (!c0 || !c2 || !plainPipe || !fetchPipe) { fprintf(stderr, "fetch setup failed (%s)\n", rn_vk_image_last_error()); ok = 0; goto out; }
    {
        const uint32_t scissor[4] = {1, 12, 2, 2};
        const rn_vk_arg viaC2[1] = {{.image = c2}}, viaC0[1] = {{.image = c0}};
#define PLAIN {.pipe = plainPipe, .vertex_count = 3, .instance_count = 1, .has_scissor = 1, .scissor = {scissor[0], scissor[1], scissor[2], scissor[3]}}
#define FETCH(a) {.pipe = fetchPipe, .vertex_count = 3, .instance_count = 1, .has_scissor = 1, .scissor = {scissor[0], scissor[1], scissor[2], scissor[3]}, .fargs = (a)}
        rn_vk_target targets[3] = {{.image = c0, .clear = 1, .color = {0, 0, 0, 1}}, {0}, {.image = c2, .clear = 1, .color = {0, 1, 0, 1}}};
        const uint32_t black = 0xff000000, green = 0xff00ff00, blue = 0xff0000ff, red = 0xffff0000;
        const rn_vk_draw a[3] = {PLAIN, FETCH(viaC2), FETCH(viaC2)};
        CHECK(fetch_pass(vk, targets, a, 3, 0));
        CHECK(fetch_compare("A target 0", c0, black, green) && fetch_compare("A target 2", c2, green, blue));
        const rn_vk_draw b[2] = {FETCH(viaC2), PLAIN};
        CHECK(fetch_pass(vk, targets, b, 2, 0));
        CHECK(fetch_compare("B target 0", c0, black, red) && fetch_compare("B target 2", c2, green, red));
        const rn_vk_draw wrong[1] = {FETCH(viaC0)};                    // target 0 where target 2 is required
        CHECK(fetch_pass(vk, targets, wrong, 1, 1));
        const rn_vk_draw missing[1] = {{.pipe = fetchPipe, .vertex_count = 3, .instance_count = 1}};
        CHECK(fetch_pass(vk, targets, missing, 1, 1));
        CHECK(fetch_pass(vk, targets, b, 2, 0) && fetch_compare("after refusals, target 2", c2, green, red));
        // One draw of overlapping instances is ordered only with VK_EXT_rasterization_order_attachment_access; without it this fails rather than passes.
        if (!rn_vk_supports_ordered_fetch(vk)) {
            fprintf(stderr, "unsupported: this device has no rasterization-order colour attachment access; only the draw-to-draw cases above passed\n");
            ok = 0;
        } else {
            rn_vk_draw run = FETCH(viaC2);
            run.instance_count = 3;                                    // start green: red, blue, green; target 0 gets the previous blue, then red
            CHECK(fetch_pass(vk, targets, &run, 1, 0));
            CHECK(fetch_compare("three instances, target 0", c0, black, red) && fetch_compare("three instances, target 2", c2, green, green));
            run.instance_count = 2;                                    // distinguishes the clear colours from results: target 0 green, target 2 blue
            CHECK(fetch_pass(vk, targets, &run, 1, 0));
            CHECK(fetch_compare("two instances, target 0", c0, black, green) && fetch_compare("two instances, target 2", c2, green, blue));
        }
    }
out:
    if (fetchPipe) rn_vk_render_destroy(vk, fetchPipe);
    if (plainPipe) rn_vk_render_destroy(vk, plainPipe);
    if (c0) rn_vk_image_destroy(vk, c0);
    if (c2) rn_vk_image_destroy(vk, c2);
    free(spv);
#undef CHECK
    if (ok) puts("Fetch: plain/fetch/fetch, fetch/plain, and one draw of 3 and of 2 overlapping instances give the expected pixels in both staged images (sparse targets 0 and 2, input at set 3 binding 5); wrong or missing input target and hole/out-of-range input index refused");
    return ok;
}

static int test_color_attachment_mapping(rn_vk *vk) {
    const rn_vk_render_desc desc = {
        .vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3, .blend = {{.write_mask = 1}},
    };
    const rn_vk_color_layout identity = {
        .mapping = RN_VK_COLOR_MAP_IDENTITY, .count = 3, .formats = {RN_VK_BGRA8, 0, RN_VK_BGRA8},
    };
    rn_vk_color_layout remapped = identity;
    remapped.mapping |= 2; // logical output 0 to physical attachment 2
    rn_vk_render *left = rn_vk_render_create_mapped(vk, &desc, &remapped);
    rn_vk_render *right = rn_vk_render_create_mapped(vk, &desc, &identity);
    rn_vk_image *first = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16);
    rn_vk_image *last = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16);
    const rn_vk_target targets[3] = {
        {.image = first, .clear = 1, .color = {0, 1, 0, 1}},
        {0},
        {.image = last, .clear = 1, .color = {0, 0, 1, 1}},
    };
    const rn_vk_draw draws[2] = {
        {.pipe = left, .vertex_count = 3, .has_scissor = 1, .scissor = {1, 12, 2, 2}},
        {.pipe = right, .vertex_count = 3, .has_scissor = 1, .scissor = {4, 12, 2, 2}},
    };
    int ok = left && right && first && last;
    if (ok) {
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
        ok = batch && !rn_vk_render_pass(batch, targets, 3, draws, 2);
        if (ok) ok = !rn_vk_render_batch_finish(batch);
        else if (batch) rn_vk_render_batch_abort(batch);
    }
    if (ok) {
        ok = rn_vk_image_sync_to_host(vk, first) && rn_vk_image_sync_to_host(vk, last);
        const uint32_t *front = rn_vk_image_staging(first), *back = rn_vk_image_staging(last);
        for (unsigned y = 0; ok && y < 16; y++)
            for (unsigned x = 0; ok && x < 16; x++) {
                const uint32_t frontColor = y >= 12 && y < 14 && x >= 4 && x < 6 ? 0xffffff00u : 0xff00ff00u;
                const uint32_t backColor = y >= 12 && y < 14 && x >= 1 && x < 3 ? 0xffff00ffu : 0xff0000ffu;
                ok = front[y * 16 + x] == frontColor && back[y * 16 + x] == backColor;
            }
    }
    rn_vk_color_layout inconsistent = remapped;
    inconsistent.formats[2] = RN_VK_RGBA8;
    rn_vk_render *invalid = rn_vk_render_create_mapped(vk, &desc, &inconsistent);
    if (invalid) { rn_vk_render_destroy(vk, invalid); ok = 0; }
    rn_vk_render_desc duplicate = desc;
    duplicate.ntargets = 3;
    duplicate.target_formats[2] = RN_VK_BGRA8;
    invalid = rn_vk_render_create_mapped(vk, &duplicate, &remapped);
    if (invalid) { rn_vk_render_destroy(vk, invalid); ok = 0; }
    rn_vk_render_desc coverage = desc;
    coverage.alpha_to_coverage = 1;
    invalid = rn_vk_render_create_mapped(vk, &coverage, &remapped);
    if (invalid) { rn_vk_render_destroy(vk, invalid); ok = 0; }
    if (last) rn_vk_image_destroy(vk, last);
    if (first) rn_vk_image_destroy(vk, first);
    if (right) rn_vk_render_destroy(vk, right);
    if (left) rn_vk_render_destroy(vk, left);
    if (ok) puts("Color attachment mapping: sparse physical slots, per-draw changes, write masks and format validation");
    else fprintf(stderr, "color attachment mapping failed: %s\n", rn_vk_last_error(vk));
    return ok;
}

static int test_render_timestamps(rn_vk *vk) {
    const uint64_t guard = 0xDEADBEEFDEADBEEFull;
    rn_vk_image *image = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16);
    rn_vk_buffer *heap = rn_vk_buffer_create(vk, sizeof(uint64_t[7]));
    rn_vk_buffer *readback = rn_vk_buffer_create(vk, sizeof(uint64_t[7]));
    const rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3, .blend = {{.write_mask = 15}}};
    rn_vk_render *pipe = rn_vk_render_create(vk, &desc);
    uint64_t *cpu = rn_vk_buffer_contents(heap);
    const uint64_t *gpu = rn_vk_buffer_contents(readback);
    int ok = image && pipe && cpu && gpu;
    if (!ok) goto cleanup;
    for (unsigned i = 0; i < 7; i++) cpu[i] = guard;
    const rn_vk_target target = {.image = image, .clear = 1, .color = {0, 0, 1, 1}};
    const rn_vk_draw draws[] = {
        {.pipe = pipe, .vertex_count = 3}, {.pipe = pipe, .vertex_count = 3, .barrier_before = 1},
    };
    const rn_vk_render_timestamp timestamps[] = {
        {heap, 8, 0, RN_VK_TIMESTAMP_VERTEX},
        {heap, 16, 1, RN_VK_TIMESTAMP_VERTEX},
        {heap, 24, 1, RN_VK_TIMESTAMP_FRAGMENT},
        {heap, 24, 2, RN_VK_TIMESTAMP_FRAGMENT},
        {heap, 32, 2, RN_VK_TIMESTAMP_FRAGMENT},
    };
    rn_vk_pass_extra extra = {.timestamps = timestamps, .timestamp_count = 5};
    const rn_vk_render_timestamp invalid = {heap, sizeof(uint64_t[7]), 0, RN_VK_TIMESTAMP_VERTEX};
    const rn_vk_pass_extra rejected = {.timestamps = &invalid, .timestamp_count = 1};
    const rn_vk_render_timestamp emptyPass = {heap, 40, 0, RN_VK_TIMESTAMP_FRAGMENT};
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    ok = batch && rn_vk_render_pass_ex(batch, &target, 1, NULL, &rejected, draws, 2) &&
        !rn_vk_render_pass_ex(batch, &target, 1, NULL, &extra, draws, 2);
    extra.timestamps = &emptyPass;
    extra.timestamp_count = 1;
    ok = ok && !rn_vk_render_pass_ex(batch, &target, 1, NULL, &extra, NULL, 0) &&
        rn_vk_render_batch_copy_buffer(batch, heap, 0, readback, 0, sizeof(uint64_t[7])) > 0;
    if (batch && !ok) rn_vk_render_batch_abort(batch);
    if (ok) ok = !rn_vk_render_batch_finish(batch);
    if (ok) {
        ok = !memcmp(cpu, gpu, sizeof(uint64_t[7])) && cpu[0] == guard && cpu[6] == guard;
        for (unsigned i = 1; i < 6; i++) if (!cpu[i] || cpu[i] == guard) ok = 0;
    }
cleanup:
    if (readback) rn_vk_buffer_destroy(vk, readback);
    if (heap) rn_vk_buffer_destroy(vk, heap);
    if (pipe) rn_vk_render_destroy(vk, pipe);
    if (image) rn_vk_image_destroy(vk, image);
    if (ok) puts("Render timestamps: vertex, fragment, split pass, repeated entry and empty pass match GPU readback");
    else fprintf(stderr, "render timestamps failed: %s\n", rn_vk_last_error(vk));
    return ok;
}

int main(int argc, char **argv) {
    if (argc >= 2 && (!strcmp(argv[1], "--caret-damage") || !strcmp(argv[1], "--caret-field"))) {
        const int field = !strcmp(argv[1], "--caret-field");
        if (argc != (field ? 7 : 3)) {
            fprintf(stderr, "usage: %s --caret-damage DIR | --caret-field DIR vert.spv copy.spv field1.spv field2.spv\n", argv[0]);
            return 2;
        }
        if (!rn_test_swiftshader_dir(argv[2])) return 2;
        char error[256];
        rn_vk *vk = rn_vk_open(argv[2], error, sizeof(error));
        if (!vk) { fprintf(stderr, "%s\n", error); return 1; }
        const int ok = field ? test_caret_field(vk, argv + 3) : test_caret_damage(vk) && test_caret_feedback(vk);
        rn_vk_close(vk);
        return ok ? 0 : 1;
    }
    if (argc >= 2 && !strcmp(argv[1], "--fetch") && argc != 4) {
        fprintf(stderr, "usage: %s --fetch DIR fetch.spv\n", argv[0]);
        return 2;
    }
    if (argc == 4 && !strcmp(argv[1], "--fetch")) {
        if (!rn_test_swiftshader_dir(argv[2])) return 2;
        char error[256];
        rn_vk *vk = rn_vk_open(argv[2], error, sizeof(error));
        if (!vk) { fprintf(stderr, "%s\n", error); return 1; }
        const int ok = test_fetch(vk, argv[3]);
        rn_vk_close(vk);
        return ok ? 0 : 1;
    }
    if (argc >= 2 && !strcmp(argv[1], "--visibility") && argc != 3) {
        fprintf(stderr, "usage: %s --visibility DIR\n", argv[0]);
        return 2;
    }
    if (argc == 3 && !strcmp(argv[1], "--visibility")) {
        if (!rn_test_swiftshader_dir(argv[2])) return 2;
        char error[256];
        rn_vk *vk = rn_vk_open(argv[2], error, sizeof(error));
        if (!vk) { fprintf(stderr, "%s\n", error); return 1; }
        const int ok = test_visibility(vk);
        rn_vk_close(vk);
        return ok ? 0 : 1;
    }
    if (argc >= 2 && !strcmp(argv[1], "--render-timestamps")) {
        if (argc != 3) { fprintf(stderr, "usage: %s --render-timestamps DIR\n", argv[0]); return 2; }
        if (!rn_test_swiftshader_dir(argv[2])) return 2;
        char error[256];
        rn_vk *vk = rn_vk_open(argv[2], error, sizeof(error));
        if (!vk) { fprintf(stderr, "%s\n", error); return 1; }
        const int ok = test_render_timestamps(vk);
        rn_vk_close(vk);
        return ok ? 0 : 1;
    }
    if (argc >= 2 && !strcmp(argv[1], "--color-attachment-map")) {
        if (argc != 3) { fprintf(stderr, "usage: %s --color-attachment-map DIR\n", argv[0]); return 2; }
        if (!rn_test_swiftshader_dir(argv[2])) return 2;
        char error[256];
        rn_vk *vk = rn_vk_open(argv[2], error, sizeof(error));
        if (!vk) { fprintf(stderr, "%s\n", error); return 1; }
        const int ok = test_color_attachment_mapping(vk);
        rn_vk_close(vk);
        return ok ? 0 : 1;
    }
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
