// SPDX-License-Identifier: BSD-3-Clause
// Opt-in macOS RX 7600 test. Like metal_pipeline_test, include the backend to
// substitute a private slot, time the exact fence call and inspect allocation
// flags. No display role, physical slot import, display lease or presentation.
#include "../../RedNaviMTL/rn_vk.c"
#include "../../mesa-bridge/test/vk_draw_spv.h"
#include "../../tools/rn_mtl_color_spv.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach_time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s failed\n", __LINE__, #x); exit(1); } } while (0)
enum { W = 1920, H = 1080, ROW = W * 4, BYTES = ROW * H, SCAN = 1, HOST = 2 };
static PFN_vkWaitForFences realWait;
static uint64_t waitBegin, waitEnd;
static unsigned waits;
static VKAPI_ATTR VkResult VKAPI_CALL timed_wait(VkDevice d, uint32_t n, const VkFence *f, VkBool32 all, uint64_t timeout) {
    waitBegin = rn_uptime_raw_ns();
    VkResult rc = realWait(d, n, f, all, timeout);
    waitEnd = rn_uptime_raw_ns();
    waits++;
    return rc;
}

// Sample the device clock only through the calibrated extension. The normal
// rn_vk_sample_timestamps fallback would submit another command and wait.
typedef struct { uint64_t cpu, gpu, span, deviation; } Pair;
static Pair calibrate(rn_vk *vk) {
    Pair p = {0};
    if (!vk->GetCalibratedTimestamps) return p;
    VkCalibratedTimestampInfoKHR device = {.sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR,
        .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR};
    uint64_t start = rn_uptime_raw_ns();
    VkResult r = vk->GetCalibratedTimestamps(vk->dev, 1, &device, &p.gpu, &p.deviation);
    p.span = rn_uptime_raw_ns() - start;
    if (r != VK_SUCCESS || !p.gpu) return (Pair){0};
    p.cpu = start + p.span / 2;
    return p;
}

static IOSurfaceRef new_surface(int pitch) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfaceBytesPerRow, kIOSurfacePixelFormat};
    int values[] = {W, H, 4, pitch, 0x42475241};
    const void *numbers[5];
    for (int i = 0; i < 5; i++) numbers[i] = CFNumberCreate(NULL, kCFNumberIntType, values + i);
    CFDictionaryRef props = CFDictionaryCreate(NULL, keys, numbers, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef io = IOSurfaceCreate(props);
    CFRelease(props);
    for (int i = 0; i < 5; i++) CFRelease(numbers[i]);
    CHECK(io && IOSurfaceGetBytesPerRow(io) == (size_t)pitch && IOSurfaceGetAllocSize(io) >= (size_t)pitch * H);
    CHECK(!IOSurfaceLock(io, 0, NULL));
    memset(IOSurfaceGetBaseAddress(io), 0xa5, (size_t)pitch * H);
    CHECK(!IOSurfaceUnlock(io, 0, NULL));
    return io;
}

static uint8_t luma(unsigned x, unsigned y) { return (uint8_t)(x * 13 + y * 5); }
static void verify(const uint8_t *base, int pitch, int draw, int odd) {
    CHECK(base);
    for (int y = 0; y < H; y++) {
        const uint32_t *line = (const uint32_t *)(base + y * pitch);
        for (int x = 0; x < W; x++) {
            unsigned v = odd ? 255 - luma(x,y) : luma(x,y);
            uint32_t expected = draw ? 0xff000000u | (v * 0x10101u) : odd ? 0xff00ff00u : 0xffff0000u;
            if (line[x] != expected) {
                fprintf(stderr, "pixel %d,%d: %08x != %08x\n", x, y, line[x], expected);
                exit(1);
            }
        }
        for (int x = ROW; x < pitch; x++) CHECK(base[y * pitch + x] == 0xa5);
    }
}

// Bottom timestamps alone do not prevent later stages from starting early.
// Serialize only in the split variant; total-only and no-query controls below
// measure the cost of this instrumentation. Reset all four queries together.
static void stamp(rn_vk_render_batch *b, rn_vk_counter_pool *pool, unsigned index, int boundary) {
    rn_vk *v = b->vk;
    if (!index) v->CmdResetQueryPool(b->cb, pool->qp, 0, 4);
    v->CmdWriteTimestamp(b->cb, index ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         pool->qp, index);
    if (boundary) v->CmdPipelineBarrier(b->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                       0, 0, NULL, 0, NULL, 0, NULL);
}

static uint64_t elapsed_ns(rn_vk *vk, uint64_t a, uint64_t b) {
    double dt = ((b - a) & vk->timestampMask) * (double)vk->timestampPeriod;
    CHECK(dt >= 0 && dt < 1e9);
    return (uint64_t)(dt + 0.5);
}

#include "metal_pipe_patch.inc"

int main(int argc, char **argv) {
    const int paced = argc == 6 && !strcmp(argv[5], "100hz");
    const int patch = argc >= 5 && !strcmp(argv[2], "patch") && !strcmp(argv[4], "vram");
    if ((argc != 5 && !paced) || !getenv("RN_VK_DIR") || strcmp(getenv("RN_VK_DIR"), argv[1]) ||
        (!patch && strcmp(argv[2], "clear") && strcmp(argv[2], "draw")) ||
        (strcmp(argv[3], "packed") && strcmp(argv[3], "padded")) ||
        (strcmp(argv[4], "vram") && strcmp(argv[4], "host"))) {
        fprintf(stderr, "usage: RN_VK_DIR=DIR %s DIR clear|draw|patch packed|padded vram|host [100hz] (patch requires vram)\n", argv[0]);
        return 2;
    }
    char error[256] = {0};
    rn_vk_probe_info info;
    if (rn_vk_probe(argv[1], &info, error, sizeof(error)) || !strstr(info.device_name, "RX 7600 (RADV NAVI33)")) {
        fprintf(stderr, "RX 7600 RADV required: %s\n", error);
        return 2;
    }
    const int draw = patch || !strcmp(argv[2], "draw"), local = !strcmp(argv[4], "vram");
    const int pitch = ROW + (!strcmp(argv[3], "padded") ? 64 : 0);
    rn_vk *vk = rn_vk_open(argv[1], error, sizeof(error));
    CHECK(vk && strstr(rn_vk_device_name(vk), "RX 7600 (RADV NAVI33)"));
    CHECK(vk->timestampValidBits && vk->timestampPeriod > 0 && rn_vk_supports_host_buffer_import(vk));
    vk->bridgeScanout = NULL;
    CHECK(!vk->scanout[0].buffer && !vk->scanout[0].memory);
    IOSurfaceRef io = new_surface(pitch);
    rn_vk_image *image = rn_vk_image_create_surface_plane(vk, RN_VK_BGRA8, W, H, IOSurfaceGetID(io), 0, pitch);
    rn_vk_buffer *slot = local ? create_private_buffer(vk, BYTES, 1) : rn_vk_buffer_create(vk, BYTES);
    rn_vk_buffer *check = rn_vk_buffer_create(vk, BYTES);
    rn_vk_counter_pool *pool = rn_vk_counter_pool_create(vk, 4);
    CHECK(image && rn_vk_image_prepare_gpu_target(vk, image) && slot && check && pool);
    CHECK(!local || slot->inVram);
    // Initialize even lazy private allocations before the backend's raw scanout copy.
    CHECK(rn_vk_buffer_copy(vk, check, 0, slot, 0, BYTES) && !slot->needsZero);
    vk->scanout[0].buffer = slot->buf;
    vk->scanout[0].width = W;
    vk->scanout[0].height = H;
    vk->scanout[0].pitch = ROW;
    rn_vk_render *pipe = NULL;
    rn_vk_image *y = NULL, *uv = NULL;
    rn_vk_buffer *params = NULL;
    rn_vk_arg args[3] = {0};
    if (draw) {
        const rn_vk_binding bindings[] = {{.binding=0,.kind=RN_VK_SAMPLED_IMAGE}, {.binding=1,.kind=RN_VK_SAMPLED_IMAGE},
                                          {.binding=2,.kind=RN_VK_BUFFER}};
        const rn_vk_render_desc desc = {.vs=(const uint32_t *)draw_vert_spv,.vs_bytes=sizeof(draw_vert_spv),
            .fs=(const uint32_t *)rn_mtl_color_frag_spv,.fs_bytes=sizeof(rn_mtl_color_frag_spv),
            .fbinds=bindings,.nfbind=3,.ntargets=1,.target_formats={RN_VK_BGRA8},.topology=3,.blend={{.write_mask=15}}};
        pipe = rn_vk_render_create(vk, &desc);
        y = rn_vk_image_create(vk, RN_VK_R8, W, H);
        uv = rn_vk_image_create(vk, RN_VK_RG8, W / 2, H / 2);
        params = rn_vk_buffer_create(vk, 12 * sizeof(float));
        CHECK(pipe && y && uv && params);
        uint8_t *src = rn_vk_image_staging(y);
        for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) src[j * W + i] = luma(i,j);
        memset(rn_vk_image_staging(uv), 128, W * H / 2);
        rn_vk_image_host_wrote(y);
        rn_vk_image_host_wrote(uv);
        args[0].image = y; args[1].image = uv; args[2].buffer = params;
    }
    rn_vk_draw quad = {.pipe=pipe,.fargs=args,.vertex_count=3,.instance_count=1,
                       .has_viewport=1,.viewport={0,-3*H,4*W,4*H,0,1}};
    realWait = vk->WaitForFences;
    vk->WaitForFences = timed_wait;
    fprintf(stderr, "%s %s pitch=%d slot=%s local=%d timestamp=%u bits %.4f ns calibrated=%d\n",
        info.device_name, argv[2], pitch, argv[4], slot->inVram, vk->timestampValidBits, vk->timestampPeriod, !!calibrate(vk).cpu);
    mach_timebase_info_data_t tb;
    CHECK(mach_timebase_info(&tb) == KERN_SUCCESS && tb.numer);
    const uint64_t interval = 10000000ull * tb.denom / tb.numer;
    if (patch) {
        PatchTest test = {.vk=vk, .io=io, .pitch=pitch, .image=image, .slot=slot, .check=check,
                          .pool=pool, .quad=quad, .params=params};
        run_patches(&test, paced ? interval : 0);
        goto cleanup;
    }
    puts("block,mode,frame,record,submit,wait,retire,unlock,wall,gpu,render,scan,host,tail,span,deviation,drift,start");
    const char *modes[] = {"R", "RS", "RH", "RSH", "split", "bare"};
    const unsigned routes[] = {0, SCAN, HOST, SCAN|HOST, SCAN|HOST, SCAN|HOST};
    enum { K = 6, Warm = 12, Samples = 64 };
    for (int block = 0; block < K; block++) for (int step = 0; step < K; step++) {
        const int m = (block + step) % K, split = m == 4, timed = m != 5;
        const int scan = routes[m] & SCAN, host = routes[m] & HOST;
        uint64_t deadline = mach_absolute_time();
        for (int i = -Warm; i < Samples; i++) {
            if (paced) {
                CHECK(mach_wait_until(deadline) == KERN_SUCCESS);
                deadline += interval;
                if (deadline < mach_absolute_time()) deadline = mach_absolute_time() + interval;
            }
            const int odd = i & 1;
            if (draw) {
                const float data[12] = {odd ? 255 : 0, 128, (odd ? -1.f : 1.f)/255.f, 1.f/255.f, 1.4f,-0.3f,-0.7f,1.77f};
                memcpy(rn_vk_buffer_contents(params), data, sizeof(data));
            }
            const rn_vk_target color = {.image=image,.clear=1,.color={!odd,odd,0,1}};
            Pair pre = timed ? calibrate(vk) : (Pair){0};
            uint32_t seed = IOSurfaceGetSeed(io), published = seed;
            uint64_t serial = rn_vk_submitted_serial(vk);
            uint64_t start = rn_uptime_raw_ns();
            rn_vk_render_batch *b = rn_vk_render_batch_begin_async(vk);
            CHECK(b);
            if (timed) stamp(b, pool, 0, 0);
            CHECK(!rn_vk_render_pass(b, &color, 1, draw ? &quad : NULL, draw));
            rn_vk_render_batch_skip_readback(b, image);
            if (split) stamp(b, pool, 1, 1);
            if (scan) CHECK(rn_vk_render_batch_scanout_ex(b, image, 1, 0));
            if (split) stamp(b, pool, 2, 1);
            if (host) {
                CHECK(!IOSurfaceLock(io, 0, NULL));
                size_t bytes = ((size_t)(H-1) * pitch + ROW + 4095) & ~(size_t)4095;
                rn_vk_buffer *dest = rn_vk_image_host_writeback(vk, image, IOSurfaceGetBaseAddress(io), bytes);
                CHECK(dest && rn_vk_render_batch_export_host(b, image, dest, pitch, 0));
            }
            if (timed) stamp(b, pool, split ? 3 : 1, 0);
            uint64_t encoded = rn_uptime_raw_ns();
            CHECK(!rn_vk_render_batch_submit(b));
            uint64_t submitted = rn_uptime_raw_ns();
            waits = 0;
            CHECK(!rn_vk_render_batch_retire(b));
            uint64_t retired = rn_uptime_raw_ns();
            if (host) CHECK(!IOSurfaceUnlock(io, 0, &published));
            uint64_t end = rn_uptime_raw_ns();
            Pair post = timed ? calibrate(vk) : (Pair){0};
            CHECK(waits == 1 && waitBegin >= submitted && waitEnd <= retired && rn_vk_submitted_serial(vk) == serial + 1);
            CHECK(!host || (published != seed && IOSurfaceGetSeed(io) == published));
            uint64_t gpu = 0, render = 0, scanNs = 0, hostNs = 0;
            int64_t tail = 0, drift = 0;
            if (timed) {
                uint64_t tick[4];
                unsigned n = split ? 4 : 2;
                CHECK(vk->GetQueryPoolResults(vk->dev, pool->qp, 0, n, sizeof(tick), tick, sizeof(*tick), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS);
                gpu = elapsed_ns(vk, tick[0], tick[n-1]);
                CHECK(gpu);
                if (split) {
                    render = elapsed_ns(vk, tick[0], tick[1]);
                    scanNs = elapsed_ns(vk, tick[1], tick[2]);
                    hostNs = elapsed_ns(vk, tick[2], tick[3]);
                    CHECK(llabs((int64_t)gpu - (int64_t)(render + scanNs + hostNs)) <= 2);
                }
                if (pre.cpu && post.cpu) {
                    drift = (int64_t)(post.cpu - pre.cpu) - (int64_t)elapsed_ns(vk, pre.gpu, post.gpu);
                    tail = (int64_t)elapsed_ns(vk, tick[n-1], post.gpu) - (int64_t)(post.cpu - waitEnd);
                }
            }
            if (i >= 0) printf("%d,%s,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%lld,%llu,%llu,%lld,%llu\n",
                block, modes[m], i, encoded-start, submitted-encoded, waitEnd-waitBegin, retired-waitEnd, end-retired, end-start,
                gpu, render, scanNs, hostNs, tail, post.span, post.deviation, drift, start);
            // All pixel checks and any extra GPU verification copy are outside timing.
            if (i == Samples-2 || i == Samples-1) {
                if (host) {
                    CHECK(!IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL));
                    verify(IOSurfaceGetBaseAddress(io), pitch, draw, odd);
                    CHECK(!IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL));
                }
                if (scan) {
                    CHECK(rn_vk_buffer_copy(vk, slot, 0, check, 0, BYTES));
                    verify(rn_vk_buffer_contents(check), ROW, draw, odd);
                } else if (!host) {
                    rn_vk_render_batch *read = rn_vk_render_batch_begin(vk);
                    CHECK(read && rn_vk_render_batch_copy_image_to_buffer(read, image, 0, 0, 0, 0, 0, W, H, 1, check, 0, ROW, BYTES) == 1);
                    CHECK(!rn_vk_render_batch_finish(read));
                    verify(rn_vk_buffer_contents(check), ROW, draw, odd);
                }
            }
        }
    }
cleanup:
    fprintf(stderr, "bounce=%d pitch_shader=%d\n", !!vk->bounce, !!vk->exportPitcher);
    vk->WaitForFences = realWait;
    vk->scanout[0].buffer = VK_NULL_HANDLE;
    rn_vk_counter_pool_destroy(vk, pool);
    rn_vk_buffer_destroy(vk, check);
    rn_vk_buffer_destroy(vk, slot);
    if (draw) {
        rn_vk_render_destroy(vk, pipe);
        rn_vk_buffer_destroy(vk, params);
        rn_vk_image_destroy(vk, y);
        rn_vk_image_destroy(vk, uv);
    }
    rn_vk_image_destroy(vk, image);
    rn_vk_close(vk);
    CFRelease(io);
    if (patch) fprintf(stderr, "PASS: offscreen patch checks and timings\n");
    else fprintf(stderr, "PASS: %d measured frames, pixel pairs verified in all %d groups\n", K*K*Samples, K*K);
    return 0;
}
