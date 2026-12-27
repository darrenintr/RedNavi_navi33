// SPDX-License-Identifier: BSD-3-Clause
// Included only by explicit diagnostic builds. Record command parameters, never resource
// contents, user strings, shader code, addresses, or system-wide surface IDs.
// All calls run under the device's record lock; the sink is shared by devices.
static atomic_uint caret_sequence, caret_lines;
enum { CARET_MAX_LINES = 4096 };

#ifdef RN_MTL_CARET_BENCH
#include "rn_vk_caret_bench.inc"
#else
static pthread_once_t caret_once = PTHREAD_ONCE_INIT;
static FILE *caret_file;

static void caret_open(void) {
    const char *path = getenv("RN_CARET_TRACE_FILE");
    if (!path || !*path) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0 || !(caret_file = fdopen(fd, "w"))) {
        if (fd >= 0) close(fd);
        fputs("rn_caret: cannot create new trace file; tracing disabled\n", stderr);
        return;
    }
    setvbuf(caret_file, NULL, _IOLBF, 0);
}

static int caret_active(void) {
    return caret_file && atomic_load_explicit(&caret_lines, memory_order_relaxed) < CARET_MAX_LINES;
}

#endif

static unsigned caret_next(void) {
    return atomic_fetch_add_explicit(&caret_sequence, 1, memory_order_relaxed) + 1;
}

static void caret_emit(unsigned pass, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void caret_emit(unsigned pass, const char *format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof(line), format, args);
    va_end(args);
#ifdef RN_MTL_CARET_BENCH
    caret_append(pass, line, n);
#else
    flockfile(caret_file);
    unsigned count = atomic_load_explicit(&caret_lines, memory_order_relaxed);
    if (count < CARET_MAX_LINES) {
        if (count + 1 == CARET_MAX_LINES || n < 0 || (size_t)n >= sizeof(line)) {
            fprintf(caret_file, "pass=%u truncated\n", pass);
            count = CARET_MAX_LINES;
        } else if (fprintf(caret_file, "pass=%u %s\n", pass, line) < 0) {
            count = CARET_MAX_LINES;
        } else count++;
        atomic_store_explicit(&caret_lines, count, memory_order_relaxed);
    }
    funlockfile(caret_file);
#endif
}

// Views share the root ID. A new cache checkout keeps the ID but advances the
// generation, distinguishing reuse from another read of the same live texture.
static unsigned caret_image(rn_vk_image *im) {
    if (!im) return 0;
    rn_vk_image *root = im->base ? im->base : im;
    if (!root->caretId) root->caretId = caret_next();
    return root->caretId;
}

static const char *caret_load(int clear, int discard) {
    return clear ? "clear" : discard ? "dontcare" : "load";
}

static unsigned caret_begin(rn_vk_render_batch *batch, const rn_vk_target *targets, unsigned nt,
    const rn_vk_depth_target *depth, unsigned w, unsigned h, unsigned nd, int feedback) {
#ifdef RN_MTL_CARET_BENCH
    if (!caret_bench_ready(targets, nt, feedback)) return 0;
#else
    (void)feedback;
    pthread_once(&caret_once, caret_open);
    if (!caret_active()) return 0;
#endif
    if (!batch->caretId) batch->caretId = caret_next();
    const unsigned pass = caret_next();
    caret_emit(pass, "begin batch=%u index=%u mono_ns=%" PRIu64 " area=%ux%u draws=%u",
               batch->caretId, batch->count, rn_profile_now(), w, h, nd);
    for (unsigned i = 0; i < nt; i++) {
        const rn_vk_target *t = &targets[i];
        rn_vk_image *im = t->image;
        if (!im) continue;
        const rn_vk_image *root = im->base ? im->base : im;
        caret_emit(pass, "target slot=%u image=%u gen=%u size=%ux%u fmt=%u mip=%u layer=%u surface=%d"
                   " load=%s store=%s resolve=%u initialized=%d upload=%d mirror=%d",
                   i, caret_image(im), root->caretGen, im->w, im->h, im->fmt, im->level, im->layer,
                   !!root->surfId, caret_load(t->clear, t->load_dont_care), t->discard ? "discard" : "store",
                   caret_image(t->resolve), root->initialized, root->dirty, root->mirrorValid);
    }
    if (depth && depth->image) {
        rn_vk_image *im = depth->image;
        caret_emit(pass, "depth_stencil image=%u gen=%u fmt=%u depth_load=%s stencil_load=%s"
                   " depth_store=%d stencil_store=%d clear_ref=%u resolve=%u",
                   caret_image(im), (im->base ? im->base : im)->caretGen, im->fmt,
                   caret_load(depth->clear_depth, depth->load_dont_care_depth),
                   caret_load(depth->clear_stencil, depth->load_dont_care_stencil),
                   !(depth->discard || depth->discard_depth), !(depth->discard || depth->discard_stencil),
                   depth->clear_stencil ? depth->stencil : 0, caret_image(depth->resolve));
    }
    return pass;
}

static void caret_draw(unsigned pass, unsigned d, const rn_vk_draw *draw, int restart, int feedback,
                       const VkViewport *vps, const VkRect2D *scs, unsigned count) {
    if (!caret_active()) return;
    rn_vk_render *p = draw->pipe;
    if (!p->caretId) p->caretId = caret_next();
    const rn_vk_depth_state *ds = p->dynamicState && draw->has_dyn_state ? &draw->dyn_depth : &p->defaultDepth;
    const int stencil = (p->depthAspects & VK_IMAGE_ASPECT_STENCIL_BIT) && ds->stencil_test;
    caret_emit(pass, "draw d=%u pipeline=%u dynamic=%u restart=%d feedback=%d fetch=%u stencil=%d indexed=%d indirect=%d descriptors=%s",
               d, p->caretId, p->useDynamicRendering, restart, feedback, p->fetchPass, stencil,
               !!draw->index_buffer, !!draw->indirect_buffer,
               p->useDescBuf ? "buffer" : p->pushDescStage == 1 ? "push_fragment" : p->pushDescStage == 0 ? "push_vertex" : "sets");
    for (unsigned j = 0; j < count; j++) {
        const VkViewport *v = &vps[j];
        const VkRect2D *s = &scs[j];
        caret_emit(pass, "clip d=%u index=%u viewport=%.9g,%.9g,%.9g,%.9g,%.9g,%.9g scissor=%d,%d,%u,%u",
                   d, j, v->x, v->y, v->width, v->height, v->minDepth, v->maxDepth,
                   s->offset.x, s->offset.y, s->extent.width, s->extent.height);
    }
    for (unsigned i = 0; i < p->nt; i++) {
        if (p->fmts[i] == VK_FORMAT_UNDEFINED) continue;
        const VkPipelineColorBlendAttachmentState *b = &p->caretBlend[i];
        caret_emit(pass, "blend d=%u slot=%u enabled=%u mask=%u rgb=%u,%u,%u alpha=%u,%u,%u",
                   d, i, b->blendEnable, b->colorWriteMask, b->srcColorBlendFactor, b->dstColorBlendFactor,
                   b->colorBlendOp, b->srcAlphaBlendFactor, b->dstAlphaBlendFactor, b->alphaBlendOp);
    }
    if (stencil) for (unsigned side = 0; side < 2; side++) {
        const rn_vk_stencil_state *f = side ? &ds->back : &ds->front;
        caret_emit(pass, "stencil d=%u face=%s ref=%u compare=%u read=%u write=%u fail=%u depth_fail=%u pass_op=%u",
                   d, side ? "back" : "front", draw->stencil_ref[side], f->compare, f->read_mask,
                   f->write_mask, f->fail, f->depth_fail, f->pass);
    }
    for (unsigned s = 0; s < 2; s++) {
        const rn_vk_arg *push = s ? draw->fpush_args : draw->vpush_args;
        if (p->identityMode && push) {
            for (unsigned i = 0; i < p->npushSlots[s] && caret_active(); i++) {
                const rn_vk_push_slot *slot = &p->pushSlots[s][i];
                rn_vk_image *im = push[i].image;
                if (slot->slot_class != 1u || !im) continue;
                const rn_vk_image *root = im->base ? im->base : im;
                // Trace the original Metal texture even when a snapshot supplies the sample.
                caret_emit(pass, "binding d=%u set=1 binding=0 element=%u kind=%u image=%u gen=%u"
                           " size=%ux%u fmt=%u mip=%u layer=%u surface=%d stage=%u slot=%u",
                           d, im->heapSlot, RN_VK_SAMPLED_IMAGE, caret_image(im), root->caretGen,
                           im->w, im->h, im->fmt, im->level, im->layer, !!root->surfId, slot->stage, slot->slot_index);
            }
        }
        const rn_vk_arg *args = s ? draw->fargs : draw->vargs;
        if (!args) continue;
        unsigned ai = 0;
        for (unsigned i = 0; i < p->n[s]; i++) {
            const unsigned kind = p->kinds[s][i], n = p->counts[s][i] ? p->counts[s][i] : 1;
            switch (kind) {
            case RN_VK_SAMPLED_IMAGE: case RN_VK_STORAGE_IMAGE: case RN_VK_INPUT_ATTACHMENT:
            case RN_VK_UNIFORM_TEXEL_BUFFER: case RN_VK_STORAGE_TEXEL_BUFFER: case RN_VK_STORAGE_MIP_CHAIN:
            case RN_VK_IMAGEBLOCK: case RN_VK_TILE_ATTACHMENT: case RN_VK_SHADOW_STENCIL:
                for (unsigned j = 0; j < n && caret_active(); j++) {
                    rn_vk_image *im = args[ai + j].image;
                    if (!im) continue;
                    const rn_vk_image *root = im->base ? im->base : im;
                    // Input attachments use their own descriptor set, not the fragment set.
                    const unsigned set = kind == RN_VK_INPUT_ATTACHMENT ? 3 : s;
                    caret_emit(pass, "binding d=%u set=%u binding=%u element=%u kind=%u image=%u gen=%u"
                               " size=%ux%u fmt=%u mip=%u layer=%u surface=%d",
                               d, set, p->binds[s][i], j, kind, caret_image(im), root->caretGen,
                               im->w, im->h, im->fmt, im->level, im->layer, !!root->surfId);
                }
                break;
            }
            ai += n;
        }
    }
}
