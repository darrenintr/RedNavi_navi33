// SPDX-License-Identifier: BSD-3-Clause
// Included only in metal_pipe_stages. One private image, one plane, one writer,
// no outstanding frames. The fixture owns the scissor list and all host access.
// Neither exclusive ownership nor complete damage follows from an IOSurface seed.
enum { MaxRects = 16 };
typedef struct { unsigned x, y, w, h; } PatchRect;
typedef struct { unsigned n; PatchRect rect[MaxRects]; } Patches;
typedef struct {
    rn_vk *vk;
    IOSurfaceRef io;
    int pitch;
    rn_vk_image *image;
    rn_vk_buffer *slot, *check, *params;
    rn_vk_counter_pool *pool;
    rn_vk_draw quad;
    uint32_t *reference;
    uint32_t seed;
    int valid;
    unsigned verified;
} PatchTest;

typedef struct { uint64_t start, wall, wait, gpu, host; int partial; } PatchTime;
static const Patches whole = {1, {{0, 0, W, H}}};

// Validate the entire plan before emitting any writes. Conservative rejection
// rather than clipping an incomplete damage description or copying twice.
static int patch_plan(PatchTest *t, rn_vk_buffer *dst, const Patches *p, VkBufferImageCopy *regions) {
    const rn_vk_host_copy layout = {t->image, dst, t->pitch, 0};
    if (!p || !p->n || p->n > MaxRects || !host_copies_valid(&layout, 1) || dst->needsZero ||
        t->image->format != RN_VK_BGRA8 || t->image->w != W || t->image->h != H) return 0;
    for (unsigned i = 0; i < p->n; i++) {
        PatchRect r = p->rect[i];
        if (!r.w || !r.h || r.x >= W || r.y >= H || r.w > W - r.x || r.h > H - r.y) return 0;
        for (unsigned j = 0; j < i; j++) {
            PatchRect s = p->rect[j];
            if (r.x < s.x+s.w && s.x < r.x+r.w && r.y < s.y+s.h && s.y < r.y+r.h) return 0;
        }
        rn_buffer_image_copy copy;
        if (buffer_image_copy_layout_aspect(t->image, 0, 0, r.x, r.y, 0, r.w, r.h, 1, dst,
                (size_t)r.y*t->pitch + 4*r.x, t->pitch, 0, RN_VK_BLIT_ASPECT_DEFAULT, &copy) != 1) return 0;
        regions[i] = copy.region;
    }
    return 1;
}

// Only after the full VRAM scanout copy has transitioned this exact image.
static int patch_export(PatchTest *t, rn_vk_render_batch *b, rn_vk_buffer *dst, const Patches *p) {
    VkBufferImageCopy regions[MaxRects];
    rn_vk_image *im = t->image;
    if (!t->valid || !im->initialized || im->dirty ||
        !rn_vk_render_batch_writes_image(b, im) || im->layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL ||
        !patch_plan(t, dst, p, regions)) return 0;
    VkMemoryBarrier barrier = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT};
    t->vk->CmdPipelineBarrier(b->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 1, &barrier, 0, NULL, 0, NULL);
    t->vk->CmdCopyImageToBuffer(b->cb, im->img, im->layout, dst->buf, p->n, regions);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    t->vk->CmdPipelineBarrier(b->cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 1, &barrier, 0, NULL, 0, NULL);
    rn_vk_render_batch_skip_readback(b, im);
    return 1;
}

// Independent reference, including old pixels outside every scissor.
static void patch_verify(PatchTest *t, const Patches *draw, int odd) {
    for (unsigned i = 0; i < draw->n; i++) {
        PatchRect r = draw->rect[i];
        for (unsigned y = r.y; y < r.y+r.h; y++) for (unsigned x = r.x; x < r.x+r.w; x++) {
            unsigned v = odd ? 255-luma(x,y) : luma(x,y);
            t->reference[y*W+x] = 0xff000000u | v*0x10101u;
        }
    }
    CHECK(!IOSurfaceLock(t->io, kIOSurfaceLockReadOnly, NULL));
    const uint8_t *host = IOSurfaceGetBaseAddress(t->io);
    for (int y = 0; y < H; y++) {
        CHECK(!memcmp(host+y*t->pitch, t->reference+y*W, ROW));
        for (int x = ROW; x < t->pitch; x++) CHECK(host[y*t->pitch+x] == 0xa5);
    }
    CHECK(!IOSurfaceUnlock(t->io, kIOSurfaceLockReadOnly, NULL));
    CHECK(rn_vk_buffer_copy(t->vk, t->slot, 0, t->check, 0, BYTES));
    CHECK(!memcmp(rn_vk_buffer_contents(t->check), t->reference, BYTES));
    t->verified++;
}

// draw specifies actual writes. A separate, possibly invalid plan requests a
// region copy. NULL selects the production full-export control.
static PatchTime patch_frame(PatchTest *t, const Patches *draw, const Patches *plan,
                             int odd, int reset, int corrupt, int verifyPixels) {
    rn_vk *vk = t->vk;
    rn_vk_draw draws[MaxRects];
    CHECK(draw->n && draw->n <= MaxRects);
    for (unsigned i = 0; i < draw->n; i++) {
        PatchRect r = draw->rect[i];
        draws[i] = t->quad;
        draws[i].has_scissor = 1;
        draws[i].scissor[0] = r.x; draws[i].scissor[1] = r.y;
        draws[i].scissor[2] = r.w; draws[i].scissor[3] = r.h;
    }
    const float data[12] = {odd ? 255 : 0, 128, (odd ? -1.f : 1.f)/255.f, 1.f/255.f, 1.4f,-0.3f,-0.7f,1.77f};
    memcpy(rn_vk_buffer_contents(t->params), data, sizeof(data));
    const rn_vk_target color = {.image=t->image, .clear=reset};
    if (reset) t->valid = 0;
    uint64_t serial = rn_vk_submitted_serial(vk);
    PatchTime tm = {.start=rn_uptime_raw_ns()};
    rn_vk_render_batch *b = rn_vk_render_batch_begin_async(vk);
    CHECK(b);
    stamp(b, t->pool, 0, 0);
    CHECK(!rn_vk_render_pass(b, &color, 1, draws, draw->n));
    CHECK(rn_vk_render_batch_scanout_ex(b, t->image, 1, 0));
    stamp(b, t->pool, 1, 1);
    // On this OS GetSeed inside the write lock already reflects the new
    // generation. The pre-lock check is safe only for this private fixture.
    uint32_t before = IOSurfaceGetSeed(t->io), atLock = 0;
    CHECK(!IOSurfaceLock(t->io, 0, &atLock));
    uint8_t *base = IOSurfaceGetBaseAddress(t->io);
    if (!t->verified) fprintf(stderr, "seed prior=%u lock=%u locked=%u\n", before, atLock, IOSurfaceGetSeed(t->io));
    if (t->seed != before) t->valid = 0;
    if (corrupt) {
        CHECK(t->valid && draw->rect[0].y > 0);
        uint32_t locked = IOSurfaceGetSeed(t->io);
        base[0] ^= 0xff;
        CHECK(IOSurfaceGetSeed(t->io) == locked && base[0] != (uint8_t)t->reference[0]);
        // Simulate notice of lost ownership. Seed equality alone would miss it.
        t->valid = 0;
    }
    size_t bytes = ((size_t)(H-1)*t->pitch + ROW + 4095) & ~(size_t)4095;
    rn_vk_buffer *dst = rn_vk_image_host_writeback(vk, t->image, base, bytes);
    CHECK(dst);
    tm.partial = plan && patch_export(t, b, dst, plan);
    if (!tm.partial) CHECK(rn_vk_render_batch_export_host(b, t->image, dst, t->pitch, 0));
    t->valid = 0;
    stamp(b, t->pool, 2, 0);
    CHECK(!rn_vk_render_batch_submit(b));
    waits = 0;
    CHECK(!rn_vk_render_batch_retire(b));
    CHECK(!IOSurfaceUnlock(t->io, 0, &t->seed));
    tm.wall = rn_uptime_raw_ns() - tm.start;
    if (t->seed == before || t->seed != IOSurfaceGetSeed(t->io))
        fprintf(stderr, "seed locked=%u unlock=%u current=%u verified=%u\n", before, t->seed, IOSurfaceGetSeed(t->io), t->verified);
    CHECK(t->seed != before && t->seed == IOSurfaceGetSeed(t->io));
    CHECK(waits == 1 && rn_vk_submitted_serial(vk) == serial+1);
    t->valid = 1;
    uint64_t ticks[3];
    CHECK(vk->GetQueryPoolResults(vk->dev, t->pool->qp, 0, 3, sizeof(ticks), ticks, sizeof(*ticks),
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS);
    tm.gpu = elapsed_ns(vk, ticks[0], ticks[2]);
    tm.host = elapsed_ns(vk, ticks[1], ticks[2]);
    tm.wait = waitEnd - waitBegin;
    CHECK(tm.host && tm.host <= tm.gpu && tm.wait <= tm.wall);
    if (verifyPixels) patch_verify(t, draw, odd);
    return tm;
}

static void patch_checks(PatchTest *t) {
    const Patches small = {1, {{23, 37, 151, 43}}};
    const Patches edges = {4, {{0,0,1,1}, {W-1,H-1,1,1}, {0,H-5,17,5}, {W-3,0,3,7}}};
    CHECK(!patch_frame(t, &whole, &small, 0, 1, 0, 1).partial);
    // Negative control on the private fixture only. A valid but incomplete
    // list leaves a stale host pixel even with a matching prior generation.
    Patches incomplete = edges;
    incomplete.n = 1;
    CHECK(patch_frame(t, &edges, &incomplete, 1, 0, 0, 0).partial);
    CHECK(rn_vk_buffer_copy(t->vk, t->slot, 0, t->check, 0, BYTES));
    const uint32_t *scan = rn_vk_buffer_contents(t->check);
    CHECK(!IOSurfaceLock(t->io, kIOSurfaceLockReadOnly, NULL));
    const uint32_t *base = IOSurfaceGetBaseAddress(t->io);
    CHECK(base[0] == scan[0] && base[0] != t->reference[0]);
    CHECK(base[(H-1)*(t->pitch/4)+W-1] == t->reference[W*H-1] && scan[W*H-1] != t->reference[W*H-1]);
    CHECK(!IOSurfaceUnlock(t->io, kIOSurfaceLockReadOnly, NULL));
    t->valid = 0;
    CHECK(!patch_frame(t, &edges, &edges, 1, 0, 0, 1).partial);
    CHECK(patch_frame(t, &edges, &edges, 0, 0, 0, 1).partial);
    for (unsigned i = 0; i < 32; i++) {
        Patches move = {1, {{(i*53)%1300, 5+(i*27)%720, 613-i, 317-i}}};
        CHECK(patch_frame(t, &move, &move, i&1, 0, 0, 1).partial);
    }
    CHECK(!IOSurfaceLock(t->io, 0, NULL));
    ((uint8_t *)IOSurfaceGetBaseAddress(t->io))[0] ^= 0xff;
    CHECK(!IOSurfaceUnlock(t->io, 0, NULL) && t->seed != IOSurfaceGetSeed(t->io));
    CHECK(!patch_frame(t, &small, &small, 1, 0, 0, 1).partial);
    CHECK(!patch_frame(t, &small, &small, 0, 0, 1, 1).partial);
    const Patches invalid[] = {{0}, {1, {{1,1,0,3}}}, {1, {{W-1,H-1,2,1}}},
        {1, {{1,1,3,UINT32_MAX}}}, {2, {{0,0,40,40}, {39,39,9,9}}}, {MaxRects+1, {{0}}}};
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(*invalid); i++)
        CHECK(!patch_frame(t, &small, invalid+i, !(i&1), 0, 0, 1).partial);
    CHECK(patch_frame(t, &small, &small, 1, 0, 0, 1).partial);
    fprintf(stderr, "preflight: %u verified including edges, motion, seed change, same-seed invalidation and fallback; incomplete plan detected\n", t->verified);
}

static void run_patches(PatchTest *t, uint64_t interval) {
    static const struct { const char *name; unsigned w,h,n; } shapes[] = {
        {"tiny", 64,64,1}, {"5pct", 432,240,1}, {"10pct", 576,360,1},
        {"strip10", W,108,1}, {"tiles10", 144,90,16}, {"25pct", 960,540,1},
        {"50pct", 1280,810,1}, {"100pct", W,H,1}};
    enum { Blocks=4, Warm=8, Samples=40, N=sizeof(shapes)/sizeof(*shapes) };
    t->reference = malloc(BYTES);
    CHECK(t->reference);
    patch_checks(t);
    puts("block,shape,route,frame,rects,bytes,start,wall,wait,gpu,host");
    for (unsigned block=0; block<Blocks; block++) for (unsigned step=0; step<N; step++) {
        unsigned k = (step+block*3)%N, w=shapes[k].w, h=shapes[k].h, n=shapes[k].n;
        Patches p = {.n=n};
        for (unsigned j=0; j<n; j++) {
            unsigned x = n==1 ? (133+block*219)%(W-w+1) : (j%4)*480+53+block*11;
            unsigned y = n==1 ? (79+block*115)%(H-h+1) : (j/4)*270+13+block*19;
            p.rect[j] = (PatchRect){x,y,w,h};
        }
        for (unsigned pair=0; pair<2; pair++) {
            int region = (block+k+pair)&1;
            CHECK(!patch_frame(t, &whole, NULL, 0, 1, 0, 1).partial);
            uint64_t deadline = mach_absolute_time();
            for (int i=-Warm; i<Samples; i++) {
                if (interval) {
                    CHECK(mach_wait_until(deadline) == KERN_SUCCESS);
                    deadline += interval;
                    if (deadline < mach_absolute_time()) deadline = mach_absolute_time()+interval;
                }
                // The same scissors are completely overwritten every time in a
                // timed group. Only the final two generations need CPU replay.
                PatchTime tm = patch_frame(t, &p, region ? &p : NULL, !(i&1), 0, 0, i>=Samples-2);
                CHECK(tm.partial == region);
                if (i>=0) printf("%u,%s,%s,%d,%u,%u,%llu,%llu,%llu,%llu,%llu\n", block, shapes[k].name,
                    region ? "region" : "full", i, n, region ? 4*w*h*n : BYTES, tm.start, tm.wall, tm.wait, tm.gpu, tm.host);
            }
        }
    }
    fprintf(stderr, "%d measured, %u full pixel checks on both outputs\n", Blocks*N*2*Samples, t->verified);
    free(t->reference);
}
