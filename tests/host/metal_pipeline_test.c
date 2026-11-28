// Drive the real Vulkan submission and batch cleanup paths with a queue whose
// fences advance only when the test releases them. No ICD or GPU is opened.
#include "../../RedNaviMTL/rn_vk.c"
#include "../../RedNaviMTL/rn_surface_rows.h"
#include "../../RedNaviMTL/rn_surface_seed.h"
#include "../../RedNaviMTL/rn_ms_patch.h"
#include <assert.h>
#include <fcntl.h>

static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned created, pending, signaled, waits, recoveries, freed, destroyed, reset, discarded;
    int timeout, reject;
    VkResult recovery_result;
} gpu = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};

static VkResult create_fence(VkDevice dev, const VkFenceCreateInfo *info,
                             const VkAllocationCallbacks *allocator, VkFence *out) {
    (void)dev; (void)info; (void)allocator;
    *out = (VkFence)(uintptr_t)++gpu.created;
    return VK_SUCCESS;
}

static VkResult submit(VkQueue q, uint32_t count, const VkSubmitInfo *info, VkFence fence) {
    (void)q;
    assert(count == 1 && info->commandBufferCount == 1 && *info->pCommandBuffers);
    if (gpu.reject) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    pthread_mutex_lock(&gpu.lock);
    assert((uintptr_t)fence > gpu.pending);
    gpu.pending = (unsigned)(uintptr_t)fence;
    pthread_mutex_unlock(&gpu.lock);
    return VK_SUCCESS;
}

static VkResult wait_fence(VkDevice dev, uint32_t count, const VkFence *fence, VkBool32 all, uint64_t timeout) {
    (void)dev;
    pthread_mutex_lock(&gpu.lock);
    assert(count == 1 && all && (uintptr_t)*fence <= gpu.pending);
    VkResult result;
    if (timeout == recovery_timeout_ns) {
        gpu.recoveries++;
        result = gpu.recovery_result;
    } else {
        assert(timeout == submit_timeout_ns);
        gpu.waits++;
        result = gpu.timeout ? VK_TIMEOUT : VK_SUCCESS;
    }
    pthread_cond_broadcast(&gpu.changed);
    while (result == VK_SUCCESS && gpu.signaled < (uintptr_t)*fence)
        pthread_cond_wait(&gpu.changed, &gpu.lock);
    pthread_mutex_unlock(&gpu.lock);
    return result;
}

static void assert_idle(void) { assert(gpu.signaled == gpu.pending); }
static VkResult allocate_buffer(VkDevice dev, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out) {
    (void)dev; assert(info->commandBufferCount == 1);
    *out = (VkCommandBuffer)(uintptr_t)(gpu.created + 1);
    return VK_SUCCESS;
}
static VkResult begin_buffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info) {
    assert(cb && info->flags == VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    return VK_SUCCESS;
}

static unsigned timestamps, query_reads;
static void reset_queries(VkCommandBuffer cb, VkQueryPool pool, uint32_t first, uint32_t count) {
    assert(cb && pool && !first && count == 2);
    timestamps = 0;
}
static void timestamp(VkCommandBuffer cb, VkPipelineStageFlagBits stage, VkQueryPool pool, uint32_t query) {
    assert(cb && stage == VK_PIPELINE_STAGE_TRANSFER_BIT && pool && query == timestamps);
    timestamps++;
}
static VkResult read_queries(VkDevice dev, VkQueryPool pool, uint32_t first, uint32_t count,
                             size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    (void)dev;
    assert_idle();
    assert(timestamps == 2 && pool && !first && count == 2 && size == 16 && stride == 8 && flags == VK_QUERY_RESULT_64_BIT);
    uint64_t *ticks = data;
    ticks[0] = (UINT64_C(1) << 36) - 10;
    ticks[1] = 40;
    query_reads++;
    return VK_SUCCESS;
}
static void copy_to_buffer(VkCommandBuffer cb, VkImage image, VkImageLayout layout, VkBuffer buffer,
                           uint32_t count, const VkBufferImageCopy *copies) {
    assert(cb && image && buffer && layout == VK_IMAGE_LAYOUT_GENERAL && count == 2);
    assert(copies[0].imageExtent.width == 3 && copies[1].imageExtent.width == 1);
}

static VkResult end_buffer(VkCommandBuffer cb) { assert(cb); return VK_SUCCESS; }
static void free_buffer(VkDevice dev, VkCommandPool pool, uint32_t count, const VkCommandBuffer *cb) {
    (void)dev;
    assert(count == 1 && *cb);
    if (pool) assert((uintptr_t)*cb <= gpu.signaled || (uintptr_t)*cb > gpu.pending);
    else assert_idle();
    gpu.freed++;
}
static void destroy_framebuffer(VkDevice dev, VkFramebuffer fb, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert(fb && ((uintptr_t)fb <= gpu.signaled || (uintptr_t)fb > gpu.pending)); gpu.destroyed++;
}
static void destroy_fence(VkDevice dev, VkFence fence, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert(fence && ((uintptr_t)fence <= gpu.signaled || (uintptr_t)fence > gpu.pending));
}
static VkResult reset_fence(VkDevice dev, uint32_t count, const VkFence *fences) {
    (void)dev;
    assert(count == 1 && *fences && (uintptr_t)*fences <= gpu.signaled);
    // This mock uses each fence ID as its monotonically increasing serial.
    return VK_ERROR_FEATURE_NOT_PRESENT;
}
static VkResult reset_pool(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
    (void)dev; (void)flags;
    assert(pool && (uintptr_t)pool <= gpu.signaled); gpu.reset++; return VK_SUCCESS;
}
static void destroy_pool(VkDevice dev, VkDescriptorPool pool, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert(pool && ((uintptr_t)pool <= gpu.signaled || (uintptr_t)pool > gpu.pending)); gpu.discarded++;
}

typedef struct { rn_vk *vk; int result; } worker_args;

static void *finish_batch(void *arg) {
    worker_args *work = arg;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(work->vk);
    assert(batch);
    rn_vk_buffer staging = {.buf = (VkBuffer)(uintptr_t)1};
    rn_vk_image root = {.w = 3, .h = 2, .d = 1, .layers = 1, .levels = 2, .texel = 4,
        .img = (VkImage)(uintptr_t)1, .stage = &staging};
    transfer_image(work->vk, batch->cb, &root, 0);
    batch->count = 1;
    batch->passes[0].framebuffer = (VkFramebuffer)(uintptr_t)1;
    batch->passes[0].descriptors.handle = (VkDescriptorPool)(uintptr_t)1;
    work->result = rn_vk_render_batch_finish(batch);
    return NULL;
}

static void test_retirement(rn_vk *vk, int timeout) {
    gpu.timeout = timeout;
    unsigned retired = gpu.freed, resets = gpu.reset, discarded = gpu.discarded;
    unsigned waits = gpu.waits, recoveries = gpu.recoveries;
    worker_args work = {.vk = vk};
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, finish_batch, &work));
    pthread_mutex_lock(&gpu.lock);
    while (gpu.waits == waits || (timeout && gpu.recoveries == recoveries))
        pthread_cond_wait(&gpu.changed, &gpu.lock);
    // QueueSubmit has returned. Recovery still waits for this exact fence.
    assert(gpu.signaled < gpu.pending && gpu.freed == retired && gpu.destroyed == retired);
    assert(gpu.reset == resets && gpu.discarded == discarded);
    assert(pthread_mutex_trylock(&vk->submitLock) == EBUSY);
    gpu.signaled = gpu.pending;
    pthread_cond_broadcast(&gpu.changed);
    pthread_mutex_unlock(&gpu.lock);
    assert(!pthread_join(worker, NULL));
    assert(work.result == (timeout ? 3 : 0));
    assert(gpu.recoveries == recoveries + timeout && gpu.freed == retired + 1 && gpu.destroyed == gpu.freed);
    assert(gpu.reset == resets + !timeout && gpu.discarded == discarded + timeout);
    assert(vk->submitted == vk->completed);
    gpu.timeout = 0;
}

// Exercise two outstanding submits against the mock only. Observing the later
// fence first must advance the completion prefix, never retire it twice.
static void test_order(rn_vk *vk) {
    VkFence fences[2];
    uint64_t serial[2];
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)1;
    for (int i = 0; i < 2; i++) {
        create_fence(NULL, NULL, NULL, &fences[i]);
        assert(submit_command(vk, "mock", cb, fences[i], &serial[i]) == VK_SUCCESS);
    }
    assert(serial[0] + 1 == serial[1] && vk->submitted - vk->completed == 2);
    gpu.signaled = gpu.pending;
    int executed = 0;
    for (int i = 1; i >= 0; i--) {
        assert(!wait_command(vk, "mock", fences[i], serial[i], &executed) && executed);
        assert(vk->completed == serial[1]);
    }
}

static VkResult create_pool(VkDevice dev, const VkCommandPoolCreateInfo *info,
    const VkAllocationCallbacks *allocator, VkCommandPool *pool) {
    (void)dev; (void)allocator;
    static unsigned created;
    assert(info->flags == VK_COMMAND_POOL_CREATE_TRANSIENT_BIT);
    *pool = (VkCommandPool)(uintptr_t)++created;
    return VK_SUCCESS;
}

typedef struct { rn_vk_render_batch *batch; int result; } retire_work;

static void *retire_frame(void *context) {
    retire_work *work = context;
    work->result = rn_vk_render_batch_retire(work->batch);
    return NULL;
}

static void signal_fence(unsigned fence) {
    pthread_mutex_lock(&gpu.lock);
    gpu.signaled = fence;
    pthread_cond_broadcast(&gpu.changed);
    pthread_mutex_unlock(&gpu.lock);
}

static rn_vk_render_batch *record_frame(rn_vk *vk) {
    rn_vk_render_batch *frame = rn_vk_render_batch_begin_async(vk);
    assert(frame);
    frame->count = 1;
    frame->passes[0].framebuffer = (VkFramebuffer)(uintptr_t)(gpu.created + 1);
    frame->passes[0].descriptors.handle = (VkDescriptorPool)(uintptr_t)(gpu.created + 1);
    return frame;
}

static void accepted(void *context) { (*(unsigned *)context)++; }

static void test_frame_ring(rn_vk *vk) {
    vk->CreateCommandPool = create_pool;
    unsigned submissions = 0;
    rn_vk_submit_observer previous = rn_vk_observe_submits((rn_vk_submit_observer){accepted, &submissions});
    rn_vk_render_batch *first = record_frame(vk);
    assert(!submissions && rn_vk_render_batch_submit(first) == 0 && submissions == 1);
    const unsigned first_fence = (unsigned)(uintptr_t)first->fence;
    const VkCommandPool first_pool = first->pool;
    unsigned freed = gpu.freed, waits = gpu.waits;
    retire_work work = {.batch = first};
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, retire_frame, &work));
    pthread_mutex_lock(&gpu.lock);
    while (gpu.waits == waits) pthread_cond_wait(&gpu.changed, &gpu.lock);
    assert(gpu.freed == freed && gpu.signaled < first_fence);
    pthread_mutex_unlock(&gpu.lock);

    // Fill the remaining async frame slots while the first wait blocks.
    rn_vk_render_batch *extra[RN_VK_FRAME_SLOTS - 1];
    for (unsigned s = 0; s < RN_VK_FRAME_SLOTS - 1; s++) {
        extra[s] = record_frame(vk);
        assert(extra[s]->pool != first_pool && rn_vk_render_batch_submit(extra[s]) == 0 && submissions == 2 + s);
    }
    assert(!rn_vk_render_batch_begin_async(vk));
    signal_fence(first_fence);
    assert(!pthread_join(worker, NULL) && work.result == 0 && gpu.freed == freed + 1);
    assert(vk->submitted - vk->completed == RN_VK_FRAME_SLOTS - 1);
    rn_vk_render_batch *recycled = record_frame(vk);
    assert(recycled->pool == first_pool);
    rn_vk_render_batch_abort(recycled);
    signal_fence(gpu.pending);
    for (unsigned s = 0; s < RN_VK_FRAME_SLOTS - 1; s++)
        assert(!rn_vk_render_batch_retire(extra[s]));

    const unsigned base_submissions = submissions;
    gpu.reject = 1;
    assert(rn_vk_render_batch_submit(record_frame(vk)) == 2 && submissions == base_submissions);
    gpu.reject = 0;
    assert(!vk->frameSlots);

    rn_vk_render_batch *late = record_frame(vk);
    assert(!rn_vk_render_batch_submit(late) && submissions == base_submissions + 1);
    signal_fence(gpu.pending);
    gpu.timeout = 1;
    assert(rn_vk_render_batch_retire(late) == 3 && !vk->frameSlots && !rn_vk_device_failed(vk));

    rn_vk_render_batch *stuck = record_frame(vk);
    assert(!rn_vk_render_batch_submit(stuck) && submissions == base_submissions + 2);
    freed = gpu.freed;
    gpu.recovery_result = VK_ERROR_OUT_OF_HOST_MEMORY;
    assert(rn_vk_render_batch_retire(stuck) == RN_VK_UNCONFIRMED);
    assert(rn_vk_device_failed(vk) && rn_vk_device_quarantined(vk));
    assert(gpu.freed == freed && vk->frameSlots && !rn_vk_render_batch_begin(vk));
    // End the fake device lifetime. The production quarantine intentionally
    // retains these objects until process teardown.
    free(stuck);
    rn_vk_observe_submits(previous);
}

static void copy_from_buffer(VkCommandBuffer cb, VkBuffer buffer, VkImage image, VkImageLayout layout,
                             uint32_t count, const VkBufferImageCopy *copies) {
    assert(cb && image && buffer && layout == VK_IMAGE_LAYOUT_GENERAL && count == 1);
    assert(copies[0].bufferOffset == 36 && copies[0].imageOffset.y == 3 && copies[0].imageExtent.height == 2);
}

static void noop_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                         uint32_t mc, const VkMemoryBarrier *m, uint32_t bc, const VkBufferMemoryBarrier *b,
                         uint32_t ic, const VkImageMemoryBarrier *img) {
    (void)cb; (void)s; (void)d; (void)f; (void)mc; (void)m; (void)bc; (void)b; (void)ic; (void)img;
}

static void test_damage_upload(rn_vk *vk) {
    rn_vk_buffer staging = {.buf = (VkBuffer)(uintptr_t)1};
    rn_vk_image image = {.w = 3, .h = 6, .d = 1, .levels = 1, .layers = 1, .texel = 4,
        .img = (VkImage)(uintptr_t)1, .stage = &staging, .surfId = 17, .initialized = 1, .mirrorValid = 1};
    rn_vk_surface_host_wrote_rows(&image, 4, 5);
    rn_vk_surface_host_wrote_rows(&image, 3, 4);
    assert(image.dirty && image.dirtyFirst == 3 && image.dirtyEnd == 5);
    vk->CmdCopyBufferToImage = copy_from_buffer;
    vk->CmdPipelineBarrier = noop_barrier;
    rn_vk_image *list[1] = {&image};
    images_in(vk, (VkCommandBuffer)(uintptr_t)1, list, 1);
    assert(!image.dirty && !image.dirtyFirst && !image.dirtyEnd);
    rn_vk_image_host_wrote(&image);
    rn_vk_surface_host_wrote_rows(&image, 4, 5);
    assert(image.dirty && !image.dirtyEnd);
}

static rn_vk_image *cached_surface(uint32_t plane, size_t pitch, size_t size) {
    rn_vk_image *image = calloc(1, sizeof(*image));
    rn_vk_buffer *stage = calloc(1, sizeof(*stage));
    assert(image && stage);
    stage->size = size;
    image->stage = stage;
    image->allocationBytes = 2 * size;
    image->surfId = 17;
    image->surfPlane = plane;
    image->surfPitch = pitch;
    image->format = RN_VK_BGRA8;
    image->viewType = VK_IMAGE_VIEW_TYPE_2D;
    image->w = 3;
    image->h = 6;
    image->d = image->layers = image->levels = image->samples = 1;
    image->lazySurface = image->mirrorValid = 1;
    return image;
}

static void test_surface_cache(rn_vk *vk) {
    vk->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    rn_vk_image *base = cached_surface(0, 16, 96);
    rn_vk_image *plane = cached_surface(1, 16, 96);
    rn_vk_image *pitch = cached_surface(0, 32, 96);
    rn_vk_image_destroy(vk, base);
    rn_vk_image_destroy(vk, plane);
    rn_vk_image_destroy(vk, pitch);
    assert(vk->imageCacheStageBytes == 288 && vk->imageCacheBytes == 576);
    rn_vk_image *match = rn_vk_image_create_surface_plane(vk, RN_VK_BGRA8, 3, 6, 17, 1, 16);
    assert(match == plane && rn_vk_image_mirror_valid(match));
    assert(vk->imageCacheStageBytes == 192 && vk->imageCacheBytes == 384);
    rn_vk_image_destroy(vk, match);
    rn_vk_image *large = cached_surface(0, 64, RN_VK_IMAGE_CACHE_STAGE_BYTES);
    rn_vk_image_destroy(vk, large);
    assert(vk->imageCacheStageBytes == RN_VK_IMAGE_CACHE_STAGE_BYTES && vk->imageCacheBytes == RN_VK_IMAGE_CACHE_BYTES);
    assert(image_cache_purge(vk) && !vk->imageCacheStageBytes && !vk->imageCacheBytes);
}

static void test_surface_rows(void) {
    unsigned char surface[] = {1, 2, 99, 3, 4, 99};
    unsigned char mirror[] = {1, 2, 3, 4};
    uint8_t previous[] = {0, 0, 0, 0}, dense[] = {1, 1, 1, 1}, sparse[] = {0, 0, 0, 1};
    assert(!rn_surface_writeback_compare(previous, 1, dense, 1, 1, 4));
    assert(rn_surface_writeback_compare(previous, 1, sparse, 1, 1, 4));
    rn_row_times times = {0};
    assert(!rn_copy_texture_rows(mirror, 2, surface, 3, 2, 2, 1, &times, NULL));
    rn_row_damage damage;
    surface[4]++; // writer changes pixels without a seed change
    assert(rn_copy_texture_rows(mirror, 2, surface, 3, 2, 2, 1, &times, &damage) == 2 && mirror[3] == 5);
    assert(damage.first == 1 && damage.end == 2);
    mirror[0]++;
    assert(rn_copy_texture_rows(surface, 3, mirror, 2, 2, 2, 0, NULL, NULL) == 4);
    assert(surface[0] == 2 && surface[2] == 99 && surface[5] == 99);
    assert(rn_copy_texture_rows(mirror, 2, (uint8_t[]){1, 2, 3, 4}, 2, 2, 2, 1, NULL, NULL) == 4);
}

static void test_rows_sample_equal(void) {
    // Equal buffers: every phase reports equal, whatever the step.
    uint8_t dst[8 * 8], src[8 * 8];
    for (unsigned i = 0; i < sizeof(dst); i++) dst[i] = src[i] = (uint8_t)(i * 7 + 3);
    for (unsigned step = 0; step <= 5; step++)
        for (unsigned phase = 0; phase < 6; phase++)
            assert(rn_rows_sample_equal(dst, 8, src, 8, 8, 8, step, phase));
    // One changed row: only the phases whose residue class covers that row see it.
    const size_t changed = 5;
    src[changed * 8] ^= 0xFF;
    for (unsigned step = 1; step <= 4; step++)
        for (unsigned phase = 0; phase < step; phase++)
            assert(rn_rows_sample_equal(dst, 8, src, 8, 8, 8, step, phase) == (phase != changed % step));
    // Padded pitches: all 8 rows at their own stride, so the change in row 5 is seen.
    uint8_t pdst[8 * 10], psrc[8 * 12];
    memset(pdst, 0, sizeof(pdst)); memset(psrc, 0, sizeof(psrc));
    for (unsigned y = 0; y < 8; y++) {
        memcpy(pdst + y * 10, dst + y * 8, 8);
        memcpy(psrc + y * 12, src + y * 8, 8);
    }
    assert(!rn_rows_sample_equal(pdst, 10, psrc, 12, 8, 8, 1, 0));
    psrc[5 * 12] = pdst[5 * 10];
    assert(rn_rows_sample_equal(pdst, 10, psrc, 12, 8, 8, 1, 0));
    // The padding bytes are never read.
    pdst[9] = 0xAA; psrc[11] = 0xBB;
    assert(rn_rows_sample_equal(pdst, 10, psrc, 12, 8, 8, 1, 0));
}

// The seed of a surface is what says whether its content moved. The comparison is skipped only when the seed did not move and
// the last sync succeeded; the fast path is on, and RN_MTL_SURFACE_SEED=0 asks for the comparison of every surface (the audit run).
static void test_surface_seed(void) {
    unsetenv("RN_MTL_SURFACE_SEED");
    assert(rn_surface_seed_fast_path_enabled());   // on by default: the audit says the seed moves with the content
    setenv("RN_MTL_SURFACE_SEED", "0", 1);
    assert(!rn_surface_seed_fast_path_enabled());  // the audit run: every surface is compared
    setenv("RN_MTL_SURFACE_SEED", "1", 1);
    assert(rn_surface_seed_fast_path_enabled());
    unsetenv("RN_MTL_SURFACE_SEED");
    assert(rn_surface_seed_unchanged(1, 7, 7));
    assert(!rn_surface_seed_unchanged(1, 8, 7));       // the seed moved: the surface is compared
    assert(!rn_surface_seed_unchanged(0, 7, 7));       // the last sync failed: the seed is no baseline
    assert(rn_surface_seed_wrapper_unchanged(1, 1, 1, 1, 1));
    assert(!rn_surface_seed_wrapper_unchanged(0, 0, 1, 1, 1));  // fresh wrapper over recycled IOSurfaceID with same seed
    assert(!rn_surface_seed_wrapper_unchanged(1, 2, 1, 1, 1));  // wrapper saw a different seed than cached image
    assert(rn_surface_seed_dma_next_clean(0, 0, 0, 1, 0) == 0);   // fresh wrapper keeps clean=0
    assert(rn_surface_seed_dma_next_clean(0, 0, 1, 0, 0) == 0);   // missing cache seed keeps clean=0
    assert(rn_surface_seed_dma_next_clean(0, 1, 1, 1, 3) == 3);   // untrusted surface stays at 3
    assert(rn_surface_seed_dma_next_clean(1, 0, 1, 1, 3) == 3);   // shared VRAM stays at 3
    unsigned dmaClean = 0;
    for (unsigned step = 0; step < 8; step++)
        dmaClean = rn_surface_seed_dma_next_clean(0, 0, 1, 1, dmaClean);
    assert(dmaClean == 8);
    assert(rn_surface_seed_dma_next_clean(0, 0, 1, 1, UINT32_MAX) == UINT32_MAX);
    assert(rn_surface_requires_pixel_check(1920, 24));
    assert(rn_surface_requires_pixel_check(1876, 24));
    assert(rn_surface_requires_pixel_check(3840, 48));
    assert(!rn_surface_requires_pixel_check(1920, 1080));
}

// The audit of the seed counts the comparisons of a window. The counters are drained when the line of the plug-in is written: a
// drain on every commit threw away the counts of the seconds in between, and the line showed a few comparisons instead of the thousand
// of the window.
static void *audit_thread(void *arg) {
    (void)arg;
    for (int i = 0; i < 1000; i++) rn_seed_audit_count(i % 2, 0);
    return NULL;
}

static void test_surface_seed_audit(void) {
    rn_seed_audit audit;
    rn_seed_audit_take(&audit);
    assert(audit.compared == 0 && audit.seed_moved == 0 && audit.changed_wo_seed == 0);
    rn_seed_audit_count(1, 0);   // the seed moved
    rn_seed_audit_count(0, 1);   // the content changed and the seed did not move
    rn_seed_audit_count(0, 0);   // nothing changed
    rn_seed_audit_take(&audit);
    assert(audit.compared == 3 && audit.seed_moved == 1 && audit.changed_wo_seed == 1);
    rn_seed_audit_take(&audit);  // the counters are empty: the window is not counted twice
    assert(audit.compared == 0 && audit.seed_moved == 0 && audit.changed_wo_seed == 0);
    rn_seed_audit_count(1, 0);
    rn_seed_audit_count(0, 0);
    rn_seed_audit_take(&audit);
    assert(audit.compared == 2 && audit.seed_moved == 1 && audit.changed_wo_seed == 0);
    // the counters are shared by the threads of the compositor
    pthread_t threads[4];
    for (int i = 0; i < 4; i++) assert(!pthread_create(&threads[i], NULL, audit_thread, NULL));
    for (int i = 0; i < 4; i++) assert(!pthread_join(threads[i], NULL));
    rn_seed_audit_take(&audit);
    assert(audit.compared == 4000 && audit.seed_moved == 2000 && audit.changed_wo_seed == 0);
}

static struct {
    unsigned bufs, mems, freedMems, maps, imgs, views, submits, barriers, copies;
    VkDeviceSize lastAllocSize, reqSize, reqAlign, lastCopyOffset;
    uint32_t lastAllocType, lastCopyRowLength;
    int allocFail;
    uint8_t dummyMap[RN_VK_BUF_SLAB_BYTES];
} slabMock;

static VkResult slab_create_buf(VkDevice dev, const VkBufferCreateInfo *info, const VkAllocationCallbacks *a, VkBuffer *out) {
    (void)dev; (void)a; (void)info;
    *out = (VkBuffer)(uintptr_t)++slabMock.bufs;
    return VK_SUCCESS;
}
static void slab_destroy_buf(VkDevice dev, VkBuffer buf, const VkAllocationCallbacks *a) {
    (void)dev; (void)a; (void)buf;
}
static void slab_buf_reqs(VkDevice dev, VkBuffer buf, VkMemoryRequirements *req) {
    (void)dev; (void)buf;
    req->size = slabMock.reqSize;
    req->alignment = slabMock.reqAlign;
    req->memoryTypeBits = 0x6; // type 1 (host coherent+cached), type 2 (device_local + host_visible)
}
static void slab_img_reqs(VkDevice dev, VkImage img, VkMemoryRequirements *req) {
    (void)dev; (void)img;
    req->size = slabMock.reqSize;
    req->alignment = slabMock.reqAlign;
    req->memoryTypeBits = 0x5; // type 0 (device_local), type 2
}
static VkResult slab_alloc_mem(VkDevice dev, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *mem) {
    (void)dev; (void)a;
    if (slabMock.allocFail) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    slabMock.lastAllocSize = info->allocationSize;
    slabMock.lastAllocType = info->memoryTypeIndex;
    *mem = (VkDeviceMemory)(uintptr_t)++slabMock.mems;
    return VK_SUCCESS;
}
static void slab_free_mem(VkDevice dev, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    if (mem) slabMock.freedMems++;
}
static VkResult slab_bind_buf(VkDevice dev, VkBuffer b, VkDeviceMemory m, VkDeviceSize off) {
    (void)dev; (void)b; (void)m; (void)off;
    return VK_SUCCESS;
}
static VkResult slab_bind_img(VkDevice dev, VkImage i, VkDeviceMemory m, VkDeviceSize off) {
    (void)dev; (void)i; (void)m; (void)off;
    return VK_SUCCESS;
}
static VkResult slab_map_mem(VkDevice dev, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void **p) {
    (void)dev; (void)m; (void)o; (void)s; (void)f;
    slabMock.maps++;
    *p = slabMock.dummyMap;
    return VK_SUCCESS;
}
static VkResult slab_create_view(VkDevice dev, const VkImageViewCreateInfo *i, const VkAllocationCallbacks *a, VkImageView *out) {
    (void)dev; (void)i; (void)a;
    *out = (VkImageView)(uintptr_t)++slabMock.views;
    return VK_SUCCESS;
}
static void slab_pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                                  uint32_t mc, const VkMemoryBarrier *m, uint32_t bc, const VkBufferMemoryBarrier *b,
                                  uint32_t ic, const VkImageMemoryBarrier *img) {
    (void)cb; (void)s; (void)d; (void)f; (void)mc; (void)m; (void)bc; (void)b; (void)ic; (void)img;
    slabMock.barriers++;
}
static void slab_copy_buf_to_img(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout l,
                                 uint32_t count, const VkBufferImageCopy *regions) {
    (void)cb; (void)src; (void)dst; (void)l;
    if (count && regions) {
        slabMock.lastCopyOffset = regions[count - 1].bufferOffset;
        slabMock.lastCopyRowLength = regions[count - 1].bufferRowLength;
    }
    slabMock.copies++;
}
static VkResult slab_sync_submit(VkQueue q, uint32_t count, const VkSubmitInfo *info, VkFence f) {
    (void)q; (void)count; (void)info; (void)f;
    slabMock.submits++;
    return VK_SUCCESS;
}
static VkResult slab_sync_wait(VkDevice dev, uint32_t count, const VkFence *f, VkBool32 all, uint64_t timeout) {
    (void)dev; (void)count; (void)f; (void)all; (void)timeout;
    return VK_SUCCESS;
}
static VkResult slab_create_fence(VkDevice dev, const VkFenceCreateInfo *info, const VkAllocationCallbacks *a, VkFence *f) {
    (void)dev; (void)info; (void)a;
    *f = (VkFence)(uintptr_t)1;
    return VK_SUCCESS;
}
static void slab_destroy_fence(VkDevice dev, VkFence f, const VkAllocationCallbacks *a) { (void)dev; (void)f; (void)a; }
static VkResult slab_reset_fence(VkDevice dev, uint32_t c, const VkFence *f) { (void)dev; (void)c; (void)f; return VK_SUCCESS; }
static void slab_free_cb(VkDevice dev, VkCommandPool p, uint32_t c, const VkCommandBuffer *cb) { (void)dev; (void)p; (void)c; (void)cb; }
static VkResult slab_alloc_cb(VkDevice dev, const VkCommandBufferAllocateInfo *i, VkCommandBuffer *cb) {
    (void)dev; (void)i; *cb = (VkCommandBuffer)(uintptr_t)1; return VK_SUCCESS;
}

static void init_slab_mock_vk(rn_vk *svk) {
    memset(svk, 0, sizeof(*svk));
    memset(&slabMock, 0, sizeof(slabMock));
    assert(!pthread_mutex_init(&svk->submitLock, NULL));
    assert(!pthread_mutex_init(&svk->renderPoolLock, NULL));
    assert(!pthread_mutex_init(&svk->slabLock, NULL));
    assert(!pthread_mutex_init(&svk->retireLock, NULL));
    svk->slabInit = 1;
    svk->retireInit = 1;
    svk->storageAlign = 64;
    svk->mp.memoryTypeCount = 3;
    svk->mp.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    svk->mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    svk->mp.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    svk->CreateBuffer = slab_create_buf;
    svk->DestroyBuffer = slab_destroy_buf;
    svk->GetBufferMemoryRequirements = slab_buf_reqs;
    svk->GetImageMemoryRequirements = slab_img_reqs;
    svk->AllocateMemory = slab_alloc_mem;
    svk->FreeMemory = slab_free_mem;
    svk->BindBufferMemory = slab_bind_buf;
    svk->BindImageMemory = slab_bind_img;
    svk->MapMemory = slab_map_mem;
    svk->CreateImageView = slab_create_view;
    svk->AllocateCommandBuffers = slab_alloc_cb;
    svk->BeginCommandBuffer = begin_buffer;
    svk->EndCommandBuffer = end_buffer;
    svk->FreeCommandBuffers = slab_free_cb;
    svk->CreateFence = slab_create_fence;
    svk->DestroyFence = slab_destroy_fence;
    svk->ResetFences = slab_reset_fence;
    svk->QueueSubmit = slab_sync_submit;
    svk->WaitForFences = slab_sync_wait;
    svk->CmdPipelineBarrier = slab_pipeline_barrier;
    svk->CmdCopyBufferToImage = slab_copy_buf_to_img;
}

static void test_slab_suballoc(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    // Buffers > RN_BUF_CACHE_MAX_BYTES and <= RN_VK_BUF_SLAB_MAX reuse a single cached GTT slab and keep disjoint aligned offsets.
    slabMock.reqSize = 128 * 1024;
    slabMock.reqAlign = 256;
    rn_vk_buffer *b0 = rn_vk_buffer_create(&svk, 128 * 1024);
    rn_vk_buffer *b1 = rn_vk_buffer_create(&svk, 128 * 1024);
    rn_vk_buffer *b2 = rn_vk_buffer_create(&svk, 128 * 1024);
    assert(b0 && b1 && b2 && slabMock.mems == 1 && slabMock.maps == 1);
    assert(slabMock.lastAllocSize == RN_VK_BUF_SLAB_BYTES && slabMock.lastAllocType == 1);
    assert(b0->slab == b1->slab && b1->slab == b2->slab);
    assert(b0->slabRegion.offset == 0 && b1->slabRegion.offset == 128 * 1024 && b2->slabRegion.offset == 256 * 1024);
    assert((uint8_t *)b1->map == (uint8_t *)b0->map + 128 * 1024);

    // Oversized buffers (> RN_VK_BUF_SLAB_MAX) bypass the slab pool cleanly.
    slabMock.reqSize = RN_VK_BUF_SLAB_MAX + 4096;
    rn_vk_buffer *big = rn_vk_buffer_create(&svk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(big && !big->slab && slabMock.mems == 2 && slabMock.lastAllocType == 1);
    rn_vk_buffer_destroy(&svk, big);
    assert(slabMock.freedMems == 1);

    // Fill slab #1 and spill into slab #2, then verify empty-slab retention keeps at most 1 idle slab.
    slabMock.reqSize = RN_VK_BUF_SLAB_MAX;
    const unsigned cap = (unsigned)((RN_VK_BUF_SLAB_BYTES - 3 * 128 * 1024) / RN_VK_BUF_SLAB_MAX);
    rn_vk_buffer *fill[16] = {0};
    for (unsigned i = 0; i <= cap; i++) fill[i] = rn_vk_buffer_create(&svk, RN_VK_BUF_SLAB_MAX);
    assert(slabMock.mems == 3); // slab #2 allocated on spill
    rn_vk_buffer_destroy(&svk, b0);
    rn_vk_buffer_destroy(&svk, b1);
    rn_vk_buffer_destroy(&svk, b2);
    for (unsigned i = 0; i <= cap; i++) rn_vk_buffer_destroy(&svk, fill[i]);
    // Two empty host slabs existed; 1 extra empty slab was freed automatically, 1 stays retained.
    assert(slabMock.freedMems == 2);
    // Purging reclaims even the last empty slab.
    assert(image_cache_purge(&svk) == 1 && slabMock.freedMems == 3);

    // Device-local images <= RN_VK_IMG_SLAB_MAX sub-allocate from type 0 VRAM slabs.
    slabMock.reqSize = 256 * 1024;
    slabMock.reqAlign = 4096;
    rn_vk_image im0 = {.img = (VkImage)(uintptr_t)1, .fmt = VK_FORMAT_B8G8R8A8_UNORM, .viewType = VK_IMAGE_VIEW_TYPE_2D, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .levels = 1, .layers = 1};
    rn_vk_image im1 = {.img = (VkImage)(uintptr_t)2, .fmt = VK_FORMAT_B8G8R8A8_UNORM, .viewType = VK_IMAGE_VIEW_TYPE_2D, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .levels = 1, .layers = 1};
    VkMemoryRequirements mr0 = {.size = 256 * 1024, .alignment = 4096, .memoryTypeBits = 0x5};
    assert(prepare_image_storage(&svk, &im0, mr0, NULL, 0));
    assert(prepare_image_storage(&svk, &im1, mr0, NULL, 0));
    assert(slabMock.mems == 4 && slabMock.lastAllocType == 0 && slabMock.lastAllocSize == RN_VK_IMG_SLAB_BYTES);
    assert(im0.slab == im1.slab && im0.slabRegion.offset == 0 && im1.slabRegion.offset == 256 * 1024);
    slab_free(&svk, im0.slab, &im0.slabRegion);
    slab_free(&svk, im1.slab, &im1.slabRegion);
    assert(image_cache_purge(&svk) == 1 && slabMock.freedMems == 4);

    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

static VkResult mock_host_ptr_props(VkDevice dev, VkExternalMemoryHandleTypeFlagBits type, const void *ptr, VkMemoryHostPointerPropertiesEXT *props) {
    (void)dev; (void)type; (void)ptr;
    props->memoryTypeBits = 0x2;
    return VK_SUCCESS;
}
static void mock_read_only_host_import(const void *addr, size_t bytes) { (void)addr; (void)bytes; }

static void test_batched_host_copy(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    rn_vk_buffer src0 = {.buf = (VkBuffer)(uintptr_t)10, .size = 16384};
    rn_vk_buffer src1 = {.buf = (VkBuffer)(uintptr_t)11, .size = 262144};
    rn_vk_image im0 = {.w = 64, .h = 64, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .img = (VkImage)(uintptr_t)1, .view = (VkImageView)(uintptr_t)1};
    rn_vk_image im1 = {.w = 960, .h = 64, .d = 1, .levels = 1, .layers = 1, .texel = 2, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .img = (VkImage)(uintptr_t)2, .view = (VkImageView)(uintptr_t)2};
    const rn_vk_host_copy copies[2] = {{&im0, &src0, 256, 0}, {&im1, &src1, 1920, 4096}};
    assert(!rn_vk_image_is_initialized(&im0) && !rn_vk_image_is_initialized(&im1));
    // Verify in-batch import records offset/rowLength and rolls back initialized state on abort.
    rn_vk_render_batch *aborted = rn_vk_render_batch_begin(&svk);
    assert(aborted && rn_vk_render_batch_import_host(aborted, copies, 2) == 1);
    assert(rn_vk_image_is_initialized(&im0) && rn_vk_image_is_initialized(&im1));
    assert(slabMock.lastCopyOffset == 4096 && slabMock.lastCopyRowLength == 960);
    rn_vk_render_batch_abort(aborted);
    assert(!rn_vk_image_is_initialized(&im0) && !rn_vk_image_is_initialized(&im1) && slabMock.submits == 0);
    // Reject unaligned plane offset.
    const rn_vk_host_copy badOffset = {&im1, &src1, 1920, 4098};
    assert(rn_vk_surfaces_copy_from_host(&svk, &badOffset, 1) == -1);
    // Full submission with both BGRA and offset NV12-style RG8 plane.
    slabMock.barriers = 0;
    slabMock.copies = 0;
    assert(rn_vk_surfaces_copy_from_host(&svk, copies, 2) == 1);
    assert(slabMock.submits == 1 && slabMock.barriers == 2 && slabMock.copies == 2);
    assert(slabMock.lastCopyOffset == 4096 && slabMock.lastCopyRowLength == 960);
    assert(rn_vk_image_is_initialized(&im0) && rn_vk_image_is_initialized(&im1));
    // Verify cached read-only hostImport survives image-cache reuse and is freed on destroy.
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    svk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    svk.bridgeReadOnlyHostImport = mock_read_only_host_import;
    slabMock.reqSize = 4096;
    slabMock.reqAlign = 4096;
    rn_vk_image *surf = cached_surface(0, 16, 96);
    void *addrA = (void *)(uintptr_t)0x100000;
    rn_vk_buffer *imp0 = rn_vk_image_host_import(&svk, surf, addrA, 8192);
    assert(imp0 && slabMock.mems == 1 && rn_vk_image_host_import(&svk, surf, addrA, 8192) == imp0 && slabMock.mems == 1);
    rn_vk_image_set_host_imported(surf, 1);
    rn_vk_image_destroy(&svk, surf);
    rn_vk_image *reused = rn_vk_image_create_surface_plane(&svk, RN_VK_BGRA8, 3, 6, 17, 0, 16);
    assert(reused == surf && rn_vk_image_host_imported(reused) && rn_vk_image_host_import(&svk, reused, addrA, 8192) == imp0 && slabMock.mems == 1);
    const VkDeviceMemory oldMem = imp0->mem;
    rn_vk_buffer *imp1 = rn_vk_image_host_import(&svk, reused, addrA, 16384);
    assert(imp1 && imp1->mem != oldMem && slabMock.mems == 2 && slabMock.freedMems == 1 && !rn_vk_image_host_imported(reused));
    reused->allocationBytes = RN_VK_IMAGE_CACHE_BYTES + 4096;
    free(reused->stage);
    reused->stage = NULL;
    rn_vk_image_destroy(&svk, reused);
    assert(slabMock.freedMems == 2);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

static void test_render_fixes(void) {
    // 1. A8 and custom swizzle component mapping.
    const VkComponentMapping a8Default = image_view_components(RN_VK_A8, NULL, 0);
    assert(a8Default.r == VK_COMPONENT_SWIZZLE_ZERO && a8Default.g == VK_COMPONENT_SWIZZLE_ZERO &&
           a8Default.b == VK_COMPONENT_SWIZZLE_ZERO && a8Default.a == VK_COMPONENT_SWIZZLE_R);
    const unsigned whiteAlpha[4] = {VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_A};
    const VkComponentMapping a8White = image_view_components(RN_VK_A8, whiteAlpha, 1);
    assert(a8White.r == VK_COMPONENT_SWIZZLE_ONE && a8White.g == VK_COMPONENT_SWIZZLE_ONE &&
           a8White.b == VK_COMPONENT_SWIZZLE_ONE && a8White.a == VK_COMPONENT_SWIZZLE_R);
    const unsigned r8Swz[4] = {VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R};
    const VkComponentMapping r8Mapped = image_view_components(RN_VK_R8, r8Swz, 1);
    assert(r8Mapped.r == VK_COMPONENT_SWIZZLE_ONE && r8Mapped.a == VK_COMPONENT_SWIZZLE_R);

    // 2. Sampler NotMipmapped forces LOD 0; compareFunction, anisotropy, mirrorClampToEdge, and reductionMode map properly.
    rn_vk mockSamplerVk = {.maxAnisotropy = 16.0f, .mirrorClampToEdge = VK_TRUE, .samplerFilterMinmax = VK_TRUE};
    rn_vk_sampler_desc sd = {.min_filter = 1, .mag_filter = 1, .mip_filter = 0, .address = {5, 1, 2},
                             .lod_min = 0.0f, .lod_max = 1000.0f, .compare_enable = 1,
                             .compare_op = VK_COMPARE_OP_LESS_OR_EQUAL, .max_anisotropy = 8.0f,
                             .reduction_mode = 1};
    VkSamplerReductionModeCreateInfo red = {0};
    const VkSamplerCreateInfo si = sampler_info(&mockSamplerVk, &sd, &red);
    assert(si.minLod == 0.0f && si.maxLod == 0.0f && si.compareEnable == VK_TRUE &&
           si.compareOp == VK_COMPARE_OP_LESS_OR_EQUAL && si.anisotropyEnable == VK_TRUE &&
           si.maxAnisotropy == 8.0f && si.addressModeU == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE &&
           si.pNext == NULL);
    sd.compare_enable = 0;
    sd.mip_filter = 2;
    sd.max_anisotropy = 32.0f;
    const VkSamplerCreateInfo siMin = sampler_info(&mockSamplerVk, &sd, &red);
    assert(siMin.maxLod == 1000.0f && siMin.maxAnisotropy == 16.0f &&
           siMin.pNext == &red && red.reductionMode == VK_SAMPLER_REDUCTION_MODE_MIN);
    sd.reduction_mode = 2;
    const VkSamplerCreateInfo siMip = sampler_info(&mockSamplerVk, &sd, &red);
    assert(siMip.maxLod == 1000.0f && siMip.maxAnisotropy == 16.0f &&
           siMip.pNext == &red && red.reductionMode == VK_SAMPLER_REDUCTION_MODE_MAX);
    const VkSamplerCreateInfo siNoFeat = sampler_info(NULL, &sd, &red);
    assert(siNoFeat.anisotropyEnable == VK_FALSE && siNoFeat.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE &&
           siNoFeat.pNext == NULL);

    // 3. Integer clear color conversion.
    VkClearColorValue cc;
    fill_clear_color(RN_VK_R32U, (const float[4]){42.0f, 0.0f, 0.0f, 1.0f}, &cc);
    assert(cc.uint32[0] == 42u && cc.uint32[3] == 1u);
    fill_clear_color(RN_VK_R32I, (const float[4]){-7.0f, 3.0f, 0.0f, 0.0f}, &cc);
    assert(cc.int32[0] == -7 && cc.int32[1] == 3);

    // 4. Cached surface preserves untrusted seed state and hostStale across reuse; view helpers delegate to root.
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    rn_vk_image *surf = cached_surface(0, 16, 96);
    surf->mirrorValid = 0;
    surf->hostStale = 1;
    rn_vk_image_set_surface_seed(surf, 123, 1, 1, 0);
    rn_vk_image view = {.base = surf};
    surf->dirty = 1;
    assert(rn_vk_image_has_host_upload(&view));
    rn_vk_image_set_mirror_valid(&view, 1);
    assert(rn_vk_image_mirror_valid(&view) && surf->mirrorValid);
    rn_vk_image_set_mirror_valid(&view, 0);
    rn_vk_image_destroy(&svk, surf);
    rn_vk_image *reused = rn_vk_image_create_surface_plane(&svk, RN_VK_BGRA8, 3, 6, 17, 0, 16);
    assert(reused == surf && reused->hostStale == 1);
    uint32_t seed = 0; int untrusted = 0; unsigned clean = 99;
    assert(rn_vk_image_surface_seed(reused, &seed, &untrusted, &clean) == 1 && seed == 123 && untrusted == 1 && clean == 0);
    // 5. Invalidating a cached surface clears seed/GPU/host-import state on all matching cached siblings
    //    (e.g. after syncToSurface or recycled IOSurfaceID), while preserving mirrorValid, untrusted, and other planes/IDs.
    rn_vk_image *sib1 = cached_surface(0, 16, 96);
    rn_vk_image *sib2 = cached_surface(0, 16, 96);
    rn_vk_image *otherPlane = cached_surface(1, 16, 96);
    rn_vk_image *otherId = cached_surface(0, 16, 96);
    otherId->surfId = 99;
    sib1->mirrorValid = 1; sib1->initialized = 1;
    sib2->mirrorValid = 1; sib2->initialized = 1;
    otherPlane->mirrorValid = 1; otherPlane->initialized = 1;
    otherId->mirrorValid = 1; otherId->initialized = 1;
    rn_vk_image_set_surface_seed(sib1, 1, 1, 0, 8);
    rn_vk_image_set_gpu_seed(sib1, 1);
    rn_vk_image_set_host_imported(sib1, 1);
    rn_vk_image_set_shared_vram_gen(sib1, 42);
    rn_vk_image_set_surface_seed(sib2, 1, 1, 1, 0);
    rn_vk_image_set_surface_seed(otherPlane, 1, 1, 0, 8);
    rn_vk_image_set_surface_seed(otherId, 1, 1, 0, 8);
    rn_vk_image_destroy(&svk, sib1);
    rn_vk_image_destroy(&svk, sib2);
    rn_vk_image_destroy(&svk, otherPlane);
    rn_vk_image_destroy(&svk, otherId);
    rn_vk_invalidate_cached_surface(&svk, 17, 0);
    assert(sib1->surfSeedValid == 0 && sib1->seedClean == 0 && sib1->gpuSeedValid == 0 &&
           sib1->hostImported == 0 && sib1->sharedVramGen == 0 && sib1->mirrorValid == 1);
    assert(sib2->surfSeedValid == 0 && sib2->seedUntrusted == 1 && sib2->mirrorValid == 1);
    assert(otherPlane->surfSeedValid == 1 && otherPlane->seedClean == 8);
    assert(otherId->surfSeedValid == 1 && otherId->seedClean == 8);
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
        if (svk.imageCache[i]) {
            free(svk.imageCache[i]->stage);
            free(svk.imageCache[i]);
            svk.imageCache[i] = NULL;
        }
    }
    free(reused->stage);
    free(reused);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

typedef struct { rn_vk *vk; rn_vk_buffer *buf; } destroy_work;
static void *destroy_buf_thread(void *arg) {
    destroy_work *w = arg;
    rn_vk_buffer_destroy(w->vk, w->buf);
    return NULL;
}

static void test_deferred_destroy_while_in_flight(rn_vk *vk) {
    memset(&slabMock, 0, sizeof(slabMock));
    vk->CreateCommandPool = create_pool;
    vk->CreateBuffer = slab_create_buf;
    vk->DestroyBuffer = slab_destroy_buf;
    vk->GetBufferMemoryRequirements = slab_buf_reqs;
    vk->GetImageMemoryRequirements = slab_img_reqs;
    vk->AllocateMemory = slab_alloc_mem;
    vk->FreeMemory = slab_free_mem;
    vk->BindBufferMemory = slab_bind_buf;
    vk->BindImageMemory = slab_bind_img;
    vk->MapMemory = slab_map_mem;
    vk->CreateImageView = slab_create_view;
    vk->DestroyImageView = NULL;
    vk->DestroyImage = NULL;
    vk->storageAlign = 64;
    vk->mp.memoryTypeCount = 3;
    vk->mp.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    vk->mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    vk->mp.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    // Create a non-slab buffer and a non-cached image so destroying them calls vkFreeMemory directly.
    slabMock.reqSize = RN_VK_BUF_SLAB_MAX + 4096;
    slabMock.reqAlign = 256;
    rn_vk_buffer *buf = rn_vk_buffer_create(vk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(buf && buf->mem && slabMock.mems == 1 && slabMock.freedMems == 0);

    rn_vk_image *im = calloc(1, sizeof(*im));
    assert(im);
    im->mem = (VkDeviceMemory)(uintptr_t)++slabMock.mems;
    im->allocationBytes = RN_VK_IMAGE_CACHE_BYTES + 4096;

    // Submit an async batch and leave it in flight on the GPU.
    rn_vk_render_batch *batch = record_frame(vk);
    assert(batch && !rn_vk_render_batch_submit(batch));
    const unsigned inFlight = (unsigned)(uintptr_t)batch->fence;

    // Destroying resources while the GPU batch is in flight must NOT call
    // vkFreeMemory (which unmaps VMID PTEs in the kext) until retirement.
    rn_vk_buffer_destroy(vk, buf);
    rn_vk_image_destroy(vk, im);
    assert(slabMock.freedMems == 0);

    // Once the in-flight fence completes and retires, both allocations are freed.
    unsigned waits = gpu.waits;
    retire_work work = {.batch = batch};
    pthread_t waiter;
    assert(!pthread_create(&waiter, NULL, retire_frame, &work));
    pthread_mutex_lock(&gpu.lock);
    while (gpu.waits == waits) pthread_cond_wait(&gpu.changed, &gpu.lock);
    assert(slabMock.freedMems == 0);
    pthread_mutex_unlock(&gpu.lock);
    signal_fence(inFlight);
    assert(!pthread_join(waiter, NULL) && work.result == 0);
    assert(slabMock.freedMems == 2);

    // Also verify a second thread destroying a buffer while this thread holds
    // submitLock (recording a synchronous frame before QueueSubmit) defers
    // vkFreeMemory until unlock_submit completes.
    rn_vk_buffer *syncBuf = rn_vk_buffer_create(vk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(syncBuf && syncBuf->mem && slabMock.freedMems == 2);
    lock_submit(vk);
    destroy_work dw = {.vk = vk, .buf = syncBuf};
    pthread_t destroyer;
    assert(!pthread_create(&destroyer, NULL, destroy_buf_thread, &dw));
    assert(!pthread_join(destroyer, NULL));
    assert(slabMock.freedMems == 2);
    unlock_submit(vk);
    assert(slabMock.freedMems == 3);
}

// Records the buffer copies of the bounce path: which buffers, offsets and sizes.
static struct {
    unsigned bufferCopies, bufToImg, imgToBuf, barriers;
    VkBuffer lastSrc, lastDst, imgCopySrc, imgCopyDst;
    VkDeviceSize lastSrcOff, lastDstOff, lastSize;
} bounceMock;

static void bounce_copy_buffer(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *regions) {
    assert(cb && count == 1 && regions);
    bounceMock.bufferCopies++;
    bounceMock.lastSrc = src; bounceMock.lastDst = dst;
    bounceMock.lastSrcOff = regions[0].srcOffset; bounceMock.lastDstOff = regions[0].dstOffset; bounceMock.lastSize = regions[0].size;
}
static void bounce_buf_to_img(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout layout,
                              uint32_t count, const VkBufferImageCopy *copies) {
    (void)cb; (void)dst; (void)layout; (void)count; (void)copies;
    bounceMock.bufToImg++;
    bounceMock.imgCopySrc = src;
}
static void bounce_img_to_buf(VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkBuffer dst,
                              uint32_t count, const VkBufferImageCopy *copies) {
    (void)cb; (void)img; (void)layout; (void)count; (void)copies;
    bounceMock.imgToBuf++;
    bounceMock.imgCopyDst = dst;
}

static void writeback_img_to_buf(VkCommandBuffer cb, VkImage img, VkImageLayout layout, VkBuffer dst,
                                 uint32_t count, const VkBufferImageCopy *copies) {
    assert(cb && img && dst && layout == VK_IMAGE_LAYOUT_GENERAL && count == 1);
    assert(copies->bufferOffset == 4096 && copies->bufferRowLength == 80);
    assert(copies->imageExtent.width == 64 && copies->imageExtent.height == 8);
    slabMock.copies++;
}

static void test_host_writeback(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.CmdCopyImageToBuffer = writeback_img_to_buf;
    vk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    void *address = (void *)(uintptr_t)0x100000;
    assert(!rn_vk_import_writeback_host(&vk, address, 8191));
    vk.mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    assert(!rn_vk_import_writeback_host(&vk, address, 8192));
    vk.mp.memoryTypes[1].propertyFlags |= VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    rn_vk_buffer *dest = rn_vk_import_writeback_host(&vk, address, 8192);
    assert(dest);
    rn_vk_buffer stage = {.buf = (VkBuffer)(uintptr_t)2};
    rn_vk_image image = {.w = 64, .h = 8, .d = 1, .layers = 1, .levels = 1, .texel = 4, .format = RN_VK_BGRA8,
        .img = (VkImage)(uintptr_t)1, .stage = &stage, .initialized = 1, .mirrorValid = 1,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .samples = VK_SAMPLE_COUNT_1_BIT};
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch);
    rn_vk_image *out[] = {&image};
    assert(batch_schedule_readback_mode(batch, out, 1, 0));
    batch->count = 1;
    assert(!rn_vk_render_batch_export_host(batch, &image, dest, 253, 4096));
    assert(!rn_vk_render_batch_export_host(batch, &image, dest, 320, 6144));
    assert(!batch->readback[0].skip && slabMock.copies == 0);
    assert(rn_vk_render_batch_export_host(batch, &image, dest, 320, 4096));
    assert(slabMock.copies == 1 && slabMock.barriers == 2 && !image.hostStale && image.mirrorValid);
    assert(rn_vk_render_batch_finish(batch) == 0);
    assert(slabMock.submits == 1 && slabMock.copies == 1 && image.hostStale && !image.mirrorValid);
    rn_vk_buffer_destroy(&vk, dest);
    assert(slabMock.freedMems == 1);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
}

static void test_bounce_transfer(void) {
    // The transfers below are not part of the traced pipeline; keep them out of the caller's event list.
    unsetenv("RN_PROFILE_PIPELINE");
    configure_profile();
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.CmdCopyBuffer = bounce_copy_buffer;
    svk.CmdCopyBufferToImage = bounce_buf_to_img;
    svk.CmdCopyImageToBuffer = bounce_img_to_buf;
    slabMock.reqSize = RN_VK_BOUNCE_BYTES;
    slabMock.reqAlign = 4096;
    rn_vk_buffer staging = {.buf = (VkBuffer)(uintptr_t)0x5150, .size = 4u << 20};
    rn_vk_image big = {.w = 1024, .h = 1024, .d = 1, .layers = 1, .levels = 1, .texel = 4,
        .img = (VkImage)(uintptr_t)0x6161, .stage = &staging, .initialized = 1,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D};
    rn_vk_buffer smallStage = {.buf = (VkBuffer)(uintptr_t)0x5252, .size = 256u << 10};
    rn_vk_image small = {.w = 256, .h = 256, .d = 1, .layers = 1, .levels = 1, .texel = 4,
        .img = (VkImage)(uintptr_t)0x6262, .stage = &smallStage, .initialized = 1,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D};
    const VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)0x777;

    // Default: a transfer over 1 MiB goes through the device-local bounce buffer, created once.
    unsetenv("RN_VK_DIRECT_TRANSFER");
    configure_vk_env();
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk, cb, &big, 1);
    assert(svk.bounce && bounceMock.bufferCopies == 1 && bounceMock.bufToImg == 1);
    assert(bounceMock.lastSrc == staging.buf && bounceMock.lastDst == svk.bounce);
    assert(!bounceMock.lastSrcOff && !bounceMock.lastDstOff && bounceMock.lastSize == (VkDeviceSize)(4u << 20));
    assert(bounceMock.imgCopySrc == svk.bounce);
    const unsigned bufs = slabMock.bufs;
    transfer_image(&svk, cb, &big, 1);
    assert(slabMock.bufs == bufs && bounceMock.bufferCopies == 2);

    // A dirty row range under 1 MiB stays on the direct copy.
    big.dirtyFirst = 100; big.dirtyEnd = 200;
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk, cb, &big, 1);
    assert(!bounceMock.bufferCopies && bounceMock.bufToImg == 1 && bounceMock.imgCopySrc == staging.buf);

    // A dirty row range over 1 MiB bounces at the range's own offset.
    big.dirtyFirst = 100; big.dirtyEnd = 400;
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk, cb, &big, 1);
    assert(bounceMock.bufferCopies == 1 && bounceMock.bufToImg == 1);
    assert(bounceMock.lastSrc == staging.buf && bounceMock.lastDst == svk.bounce);
    assert(bounceMock.lastSrcOff == 100u * 4096 && bounceMock.lastDstOff == 100u * 4096 &&
           bounceMock.lastSize == 300u * 4096);
    assert(bounceMock.imgCopySrc == svk.bounce);
    big.dirtyEnd = 0;

    // Readback of a large image: image -> bounce -> staging, the whole range.
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk, cb, &big, 0);
    assert(bounceMock.imgToBuf == 1 && bounceMock.imgCopyDst == svk.bounce && bounceMock.bufferCopies == 1);
    assert(bounceMock.lastSrc == svk.bounce && bounceMock.lastDst == staging.buf &&
           !bounceMock.lastSrcOff && !bounceMock.lastDstOff && bounceMock.lastSize == (VkDeviceSize)(4u << 20));

    // A sub-1 MiB image keeps the direct copy in both directions.
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk, cb, &small, 1);
    transfer_image(&svk, cb, &small, 0);
    assert(!bounceMock.bufferCopies && bounceMock.bufToImg == 1 && bounceMock.imgToBuf == 1 &&
           bounceMock.imgCopySrc == smallStage.buf && bounceMock.imgCopyDst == smallStage.buf);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);

    // RN_VK_DIRECT_TRANSFER=1: the direct copy is used even for the large image, and no bounce is made.
    setenv("RN_VK_DIRECT_TRANSFER", "1", 1);
    configure_vk_env();
    rn_vk svk2;
    init_slab_mock_vk(&svk2);
    svk2.CmdCopyBuffer = bounce_copy_buffer;
    svk2.CmdCopyBufferToImage = bounce_buf_to_img;
    svk2.CmdCopyImageToBuffer = bounce_img_to_buf;
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk2, cb, &big, 1);
    transfer_image(&svk2, cb, &big, 0);
    assert(!svk2.bounce && !bounceMock.bufferCopies && bounceMock.bufToImg == 1 && bounceMock.imgToBuf == 1 &&
           bounceMock.imgCopySrc == staging.buf && bounceMock.imgCopyDst == staging.buf);
    pthread_mutex_destroy(&svk2.retireLock);
    pthread_mutex_destroy(&svk2.slabLock);
    pthread_mutex_destroy(&svk2.renderPoolLock);
    pthread_mutex_destroy(&svk2.submitLock);

    unsetenv("RN_VK_DIRECT_TRANSFER");
    configure_vk_env();
}

// RN_PROFILE_PIPELINE_SECONDS stops the trace by itself: events flow until the deadline, then rn_profile_start
// returns 0 and rn_profile_end emits nothing. The events also go to stderr; they are captured in a pipe so the
// caller's own trace check sees none of them.
static void test_profile_deadline(void) {
    int pfd[2];
    assert(pipe(pfd) == 0);
    int savedErr = dup(STDERR_FILENO);
    assert(savedErr >= 0);
    assert(dup2(pfd[1], STDERR_FILENO) == STDERR_FILENO);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    setenv("RN_PROFILE_PIPELINE", "1", 1);
    setenv("RN_PROFILE_PIPELINE_SECONDS", "1", 1);
    configure_profile();
    uint64_t start = rn_profile_start();
    assert(start != 0);
    rn_profile_end("test", "before_deadline", start, 0, -1);
    sleep(2);
    assert(rn_profile_start() == 0);
    assert(rn_profile_start() == 0);   // switched off for good
    rn_profile_end("test", "after_deadline", rn_profile_start(), 0, -1);   // start is 0: nothing is emitted
    char buf[8192];
    size_t n = 0;
    ssize_t r;
    while ((r = read(pfd[0], buf + n, sizeof(buf) - 1 - n)) > 0) n += (size_t)r;
    buf[n] = 0;
    assert(strstr(buf, "stage=test path=before_deadline"));
    assert(!strstr(buf, "after_deadline"));
    dup2(savedErr, STDERR_FILENO);
    close(savedErr);
    close(pfd[0]);
    close(pfd[1]);
    unsetenv("RN_PROFILE_PIPELINE");
    unsetenv("RN_PROFILE_PIPELINE_SECONDS");
    configure_profile();
    assert(rn_profile_start() == 0);
}

static void test_ms_patch_and_shared_vram(void) {
    const char *msl =
        "struct S { texture2d_ms<float, access::read> m; };\n"
        "fragment float4 f(texture2d<float> a [[texture(0)]], texture2d_ms<float, access::read> b [[texture(2)]]) {\n"
        "  return b.read(uint2(0), 1u);\n"
        "}\n";
    uint32_t mask = 0;
    char *rewritten = rn_msl_rewrite_texture2d_ms(msl, strlen(msl), &mask);
    assert(rewritten && mask == (1u << 2));
    assert(!strstr(rewritten, "texture2d_ms") && strstr(rewritten, "texture2d<float, access::read> b [[texture(2)]]"));
    free(rewritten);

    const uint32_t spv[] = {
        0x07230203u, 0x00010000u, 0u, 14u, 0u,
        (4u << 16) | 71u, 7u, 34u, 1u,
        (4u << 16) | 71u, 7u, 33u, 32u,
        (4u << 16) | 71u, 8u, 34u, 1u,
        (4u << 16) | 71u, 8u, 33u, 34u,
        (3u << 16) | 22u, 2u, 32u,
        (4u << 16) | 23u, 3u, 2u, 4u,
        (4u << 16) | 21u, 4u, 32u, 0u,
        (9u << 16) | 25u, 5u, 2u, 1u, 0u, 0u, 0u, 1u, 0u,
        (4u << 16) | 32u, 6u, 0u, 5u,
        (4u << 16) | 59u, 6u, 7u, 0u,
        (4u << 16) | 59u, 6u, 8u, 0u,
        (4u << 16) | 43u, 4u, 10u, 1u,
        (4u << 16) | 61u, 5u, 9u, 8u,
        (7u << 16) | 95u, 3u, 11u, 9u, 12u, 0x02u, 10u,
        (5u << 16) | 103u, 13u, 13u, 9u, 10u
    };
    const uint32_t msBind = 34u;
    uint32_t *out = NULL;
    size_t outBytes = 0;
    assert(rn_spirv_patch_ms_textures(spv, sizeof(spv), 1u, &msBind, 1u, &out, &outBytes));
    assert(out && out[3] == 16u);
    free(out);

    // Test cached shared VRAM buffer lifecycle on rn_vk_image.
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    svk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    svk.bridgeReadOnlyHostImport = mock_read_only_host_import;
    slabMock.reqSize = 4096;
    slabMock.reqAlign = 4096;
    rn_vk_image *surf = cached_surface(0, 16, 96);
    const uint64_t tokA = (1ull << 62) | (17ull << 12);
    rn_vk_buffer *sb0 = rn_vk_image_shared_vram(&svk, surf, tokA, 4096);
    assert(sb0 && slabMock.mems == 1 && rn_vk_image_shared_vram(&svk, surf, tokA, 4096) == sb0 && slabMock.mems == 1);
    rn_vk_image_set_shared_vram_gen(surf, 77);
    assert(rn_vk_image_shared_vram_gen(surf) == 77);
    // Survives imageCache round-trip without re-importing.
    rn_vk_image_destroy(&svk, surf);
    rn_vk_image *reused = rn_vk_image_create_surface_plane(&svk, RN_VK_BGRA8, 3, 6, 17, 0, 16);
    assert(reused == surf && rn_vk_image_shared_vram_gen(reused) == 77 && rn_vk_image_shared_vram(&svk, reused, tokA, 4096) == sb0 && slabMock.mems == 1);
    reused->allocationBytes = vk_image_cache_bytes_limit + 4096;
    free(reused->stage);
    reused->stage = NULL;
    rn_vk_image_destroy(&svk, reused);
    assert(slabMock.freedMems == 1);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

static struct {
    unsigned rpCount, gpCount, fbCount;
    uint32_t lastRpAttCount, lastSubpassColorCount, lastColorRef[8], lastDepthRef;
    VkBool32 lastPrimRestart;
    uint32_t lastBlendAttCount;
    VkBool32 lastBlendEnable[8];
    uint32_t lastFbAttCount;
    VkImageView lastFbViews[9];
    VkImageAspectFlags lastViewAspect;
} tier1Mock;

static VkResult t1_create_shader(VkDevice d, const VkShaderModuleCreateInfo *i, const VkAllocationCallbacks *a, VkShaderModule *o) {
    (void)d; (void)i; (void)a; *o = (VkShaderModule)(uintptr_t)1; return VK_SUCCESS;
}
static void t1_destroy_shader(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) { (void)d; (void)m; (void)a; }
static VkResult t1_create_dsl(VkDevice d, const VkDescriptorSetLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkDescriptorSetLayout *o) {
    (void)d; (void)i; (void)a; *o = (VkDescriptorSetLayout)(uintptr_t)1; return VK_SUCCESS;
}
static void t1_destroy_dsl(VkDevice d, VkDescriptorSetLayout l, const VkAllocationCallbacks *a) { (void)d; (void)l; (void)a; }
static VkResult t1_create_pl(VkDevice d, const VkPipelineLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkPipelineLayout *o) {
    (void)d; (void)i; (void)a; *o = (VkPipelineLayout)(uintptr_t)1; return VK_SUCCESS;
}
static void t1_destroy_pl(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks *a) { (void)d; (void)l; (void)a; }
static VkResult t1_create_rp(VkDevice d, const VkRenderPassCreateInfo *info, const VkAllocationCallbacks *a, VkRenderPass *o) {
    (void)d; (void)a;
    tier1Mock.rpCount++;
    tier1Mock.lastRpAttCount = info->attachmentCount;
    tier1Mock.lastSubpassColorCount = info->pSubpasses[0].colorAttachmentCount;
    for (uint32_t i = 0; i < tier1Mock.lastSubpassColorCount && i < 8; i++)
        tier1Mock.lastColorRef[i] = info->pSubpasses[0].pColorAttachments[i].attachment;
    tier1Mock.lastDepthRef = info->pSubpasses[0].pDepthStencilAttachment
        ? info->pSubpasses[0].pDepthStencilAttachment->attachment : VK_ATTACHMENT_UNUSED;
    *o = (VkRenderPass)(uintptr_t)1;
    return VK_SUCCESS;
}
static void t1_destroy_rp(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks *a) { (void)d; (void)rp; (void)a; }
static VkResult t1_create_gp(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *a, VkPipeline *o) {
    (void)d; (void)c; (void)n; (void)a;
    tier1Mock.gpCount++;
    tier1Mock.lastPrimRestart = info->pInputAssemblyState->primitiveRestartEnable;
    tier1Mock.lastBlendAttCount = info->pColorBlendState->attachmentCount;
    for (uint32_t i = 0; i < tier1Mock.lastBlendAttCount && i < 8; i++)
        tier1Mock.lastBlendEnable[i] = info->pColorBlendState->pAttachments[i].blendEnable;
    *o = (VkPipeline)(uintptr_t)1;
    return VK_SUCCESS;
}
static void t1_destroy_pipe(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult t1_create_fb(VkDevice d, const VkFramebufferCreateInfo *info, const VkAllocationCallbacks *a, VkFramebuffer *o) {
    (void)d; (void)a;
    tier1Mock.fbCount++;
    tier1Mock.lastFbAttCount = info->attachmentCount;
    for (uint32_t i = 0; i < info->attachmentCount && i < 9; i++)
        tier1Mock.lastFbViews[i] = info->pAttachments[i];
    *o = (VkFramebuffer)(uintptr_t)1;
    return VK_SUCCESS;
}
static void t1_destroy_fb(VkDevice d, VkFramebuffer fb, const VkAllocationCallbacks *a) { (void)d; (void)fb; (void)a; }
static void t1_format_props(VkPhysicalDevice pd, VkFormat f, VkFormatProperties *p) {
    (void)pd; (void)f;
    memset(p, 0, sizeof(*p));
    p->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
}
static VkResult t1_create_view(VkDevice d, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *a, VkImageView *o) {
    (void)d; (void)a;
    tier1Mock.lastViewAspect = info->subresourceRange.aspectMask;
    *o = (VkImageView)(uintptr_t)99;
    return VK_SUCCESS;
}
static void t1_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) { (void)d; (void)v; (void)a; }
static VkResult t1_create_dp(VkDevice d, const VkDescriptorPoolCreateInfo *i, const VkAllocationCallbacks *a, VkDescriptorPool *o) {
    (void)d; (void)i; (void)a; *o = (VkDescriptorPool)(uintptr_t)1; return VK_SUCCESS;
}
static void t1_destroy_dp(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult t1_reset_dp(VkDevice d, VkDescriptorPool p, VkDescriptorPoolResetFlags f) { (void)d; (void)p; (void)f; return VK_SUCCESS; }
static VkResult t1_alloc_ds(VkDevice d, const VkDescriptorSetAllocateInfo *i, VkDescriptorSet *o) {
    (void)d; for (uint32_t k = 0; k < i->descriptorSetCount; k++) o[k] = (VkDescriptorSet)(uintptr_t)(k + 1); return VK_SUCCESS;
}
static void t1_noop_begin_rp(VkCommandBuffer cb, const VkRenderPassBeginInfo *i, VkSubpassContents c) { (void)cb; (void)i; (void)c; }
static void t1_noop_end_rp(VkCommandBuffer cb) { (void)cb; }
static void t1_noop_bind_pipe(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { (void)cb; (void)bp; (void)p; }
static void t1_noop_bind_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout l, uint32_t f, uint32_t c, const VkDescriptorSet *s, uint32_t dc, const uint32_t *d) {
    (void)cb; (void)bp; (void)l; (void)f; (void)c; (void)s; (void)dc; (void)d;
}
static void t1_noop_vp(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkViewport *v) { (void)cb; (void)f; (void)c; (void)v; }
static void t1_noop_sc(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkRect2D *r) { (void)cb; (void)f; (void)c; (void)r; }
static void t1_noop_bc(VkCommandBuffer cb, const float c[4]) { (void)cb; (void)c; }
static void t1_noop_sr(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t r) { (void)cb; (void)f; (void)r; }
static void t1_noop_db(VkCommandBuffer cb, float c, float cl, float s) { (void)cb; (void)c; (void)cl; (void)s; }
static void t1_noop_draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) { (void)cb; (void)vc; (void)ic; (void)fv; (void)fi; }

static void test_tier1_vk_features(void) {
    // 1. Expanded pixel formats: block dims, bytes, VkFormat, aspect, and integer clear colors.
    assert(rn_vk_format_block_dim(RN_VK_RGBA8) == 1 && rn_vk_format_texel_bytes(RN_VK_RGBA8) == 4);
    assert(rn_vk_format_block_dim(RN_VK_BC1_RGBA) == 4 && rn_vk_format_texel_bytes(RN_VK_BC1_RGBA) == 8);
    assert(rn_vk_format_block_dim(RN_VK_BC7_RGBA_SRGB) == 4 && rn_vk_format_texel_bytes(RN_VK_BC7_RGBA_SRGB) == 16);
    assert(rn_vk_format_block_dim(RN_VK_BC6H_RGBF) == 4 && vk_format(RN_VK_BC6H_RGBF) == VK_FORMAT_BC6H_SFLOAT_BLOCK);
    assert(vk_format(RN_VK_BC6H_RGBUF) == VK_FORMAT_BC6H_UFLOAT_BLOCK);
    assert(vk_format(RN_VK_RG11B10F) == VK_FORMAT_B10G11R11_UFLOAT_PACK32);
    assert(vk_format(RN_VK_RGB9E5F) == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32);
    assert(vk_format(RN_VK_B5G6R5) == VK_FORMAT_R5G6B5_UNORM_PACK16);
    assert(vk_format(RN_VK_A1BGR5) == VK_FORMAT_R5G5B5A1_UNORM_PACK16);
    assert(vk_format(RN_VK_ABGR4) == VK_FORMAT_R4G4B4A4_UNORM_PACK16);
    assert(vk_format(RN_VK_BGR5A1) == VK_FORMAT_A1R5G5B5_UNORM_PACK16);
    assert(vk_format(RN_VK_X32_STENCIL8) == VK_FORMAT_D32_SFLOAT_S8_UINT && image_aspect(RN_VK_X32_STENCIL8) == VK_IMAGE_ASPECT_STENCIL_BIT);

    // Block-compressed mip sizing including non-multiple-of-4 mip levels.
    rn_vk_image bc = {.format = RN_VK_BC7_RGBA, .w = 10, .h = 10, .d = 1, .levels = 4, .layers = 1, .texel = 16};
    assert(mip_slice_bytes(&bc, 0) == 3u * 3u * 16u); // 10x10 -> 3x3 blocks
    assert(mip_slice_bytes(&bc, 1) == 2u * 2u * 16u); // 5x5 -> 2x2 blocks
    assert(mip_slice_bytes(&bc, 2) == 1u * 1u * 16u); // 2x2 -> 1x1 block
    assert(mip_slice_bytes(&bc, 3) == 1u * 1u * 16u); // 1x1 -> 1x1 block

    // Integer clear color for newly added Uint/Sint formats.
    VkClearColorValue cc;
    fill_clear_color(RN_VK_RGBA16U, (const float[4]){1000.0f, -5.0f, 7.0f, 2.0f}, &cc);
    assert(cc.uint32[0] == 1000u && cc.uint32[1] == 0u && cc.uint32[2] == 7u && cc.uint32[3] == 2u);
    fill_clear_color(RN_VK_RG8I, (const float[4]){-12.0f, 34.0f, 0.0f, 0.0f}, &cc);
    assert(cc.int32[0] == -12 && cc.int32[1] == 34);

    // 2. Layout validation for BC and X32_Stencil8 + stencil-only view creation.
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
    svk.textureCompressionBC = VK_FALSE;
    assert(!rn_vk_supports_bc(&svk));
    assert(!valid_image_layout(&svk, RN_VK_BC7_RGBA, 16, 16, 1, 1, 1, 1, VK_IMAGE_VIEW_TYPE_2D));
    assert(!valid_image_layout(&svk, RN_VK_X32_STENCIL8, 16, 16, 1, 1, 1, 1, VK_IMAGE_VIEW_TYPE_2D));
    svk.textureCompressionBC = VK_TRUE;
    assert(rn_vk_supports_bc(&svk));
    assert(valid_image_layout(&svk, RN_VK_BC7_RGBA, 16, 16, 1, 1, 5, 1, VK_IMAGE_VIEW_TYPE_2D));
    assert(!valid_image_layout(&svk, RN_VK_BC7_RGBA, 16, 1, 1, 1, 1, 1, VK_IMAGE_VIEW_TYPE_1D));
    assert(!valid_image_layout(&svk, RN_VK_BC7_RGBA, 16, 16, 1, 4, 1, 1, VK_IMAGE_VIEW_TYPE_2D));

    memset(&tier1Mock, 0, sizeof(tier1Mock));
    svk.GetPhysicalDeviceFormatProperties = t1_format_props;
    svk.CreateImageView = t1_create_view;
    svk.DestroyImageView = t1_destroy_view;
    rn_vk_image dsRoot = {.img = (VkImage)(uintptr_t)5, .view = (VkImageView)(uintptr_t)6, .format = RN_VK_DEPTH32_STENCIL8,
        .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 32, .h = 32, .d = 1, .levels = 1, .layers = 1, .texel = 8, .samples = VK_SAMPLE_COUNT_1_BIT};
    rn_vk_image *stencilView = rn_vk_image_view_range(&svk, &dsRoot, RN_VK_X32_STENCIL8, NULL, 0, 1, 0, 1, RN_IMAGE_2D);
    assert(stencilView && stencilView->aspect == VK_IMAGE_ASPECT_STENCIL_BIT && tier1Mock.lastViewAspect == VK_IMAGE_ASPECT_STENCIL_BIT);
    rn_vk_image_destroy(&svk, stencilView);

    // 3. Sparse color attachments + independentBlend + primitiveRestartEnable.
    svk.CreateShaderModule = t1_create_shader; svk.DestroyShaderModule = t1_destroy_shader;
    svk.CreateDescriptorSetLayout = t1_create_dsl; svk.DestroyDescriptorSetLayout = t1_destroy_dsl;
    svk.CreatePipelineLayout = t1_create_pl; svk.DestroyPipelineLayout = t1_destroy_pl;
    svk.CreateRenderPass = t1_create_rp; svk.DestroyRenderPass = t1_destroy_rp;
    svk.CreateGraphicsPipelines = t1_create_gp; svk.DestroyPipeline = t1_destroy_pipe;
    svk.CreateFramebuffer = t1_create_fb; svk.DestroyFramebuffer = t1_destroy_fb;
    svk.CreateDescriptorPool = t1_create_dp; svk.DestroyDescriptorPool = t1_destroy_dp;
    svk.ResetDescriptorPool = t1_reset_dp; svk.AllocateDescriptorSets = t1_alloc_ds;
    svk.CmdBeginRenderPass = t1_noop_begin_rp; svk.CmdEndRenderPass = t1_noop_end_rp;
    svk.CmdBindPipeline = t1_noop_bind_pipe; svk.CmdBindDescriptorSets = t1_noop_bind_ds;
    svk.CmdSetViewport = t1_noop_vp; svk.CmdSetScissor = t1_noop_sc;
    svk.CmdSetBlendConstants = t1_noop_bc; svk.CmdSetStencilReference = t1_noop_sr;
    svk.CmdSetDepthBias = t1_noop_db; svk.CmdDraw = t1_noop_draw;

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc rdesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 4,
        .target_formats = {0, RN_VK_RGBA8, 0, RN_VK_RGBA16F},
        .topology = 4, // triangle strip
        .samples = 1,
        .depth_stencil_format = RN_VK_DEPTH32,
        .blend = {[1] = {.enabled = 1, .src_rgb = 6, .dst_rgb = 7, .src_a = 1, .dst_a = 7, .write_mask = 15},
                  [3] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rpStrip = rn_vk_render_create(&svk, &rdesc);
    assert(rpStrip);
    assert(tier1Mock.lastRpAttCount == 3 && tier1Mock.lastSubpassColorCount == 4);
    assert(tier1Mock.lastColorRef[0] == VK_ATTACHMENT_UNUSED && tier1Mock.lastColorRef[1] == 0);
    assert(tier1Mock.lastColorRef[2] == VK_ATTACHMENT_UNUSED && tier1Mock.lastColorRef[3] == 1);
    assert(tier1Mock.lastDepthRef == 2);
    assert(tier1Mock.lastPrimRestart == VK_TRUE);
    assert(tier1Mock.lastBlendAttCount == 4 && tier1Mock.lastBlendEnable[0] == VK_FALSE &&
           tier1Mock.lastBlendEnable[1] == VK_TRUE && tier1Mock.lastBlendEnable[3] == VK_FALSE);

    // Non-strip topology must NOT enable primitiveRestartEnable.
    rdesc.topology = 3; // triangle list
    rn_vk_render *rpList = rn_vk_render_create(&svk, &rdesc);
    assert(rpList && tier1Mock.lastPrimRestart == VK_FALSE);

    // Sparse render pass attachments create a dense framebuffer with only populated views.
    rn_vk_image c1 = {.img = (VkImage)(uintptr_t)11, .view = (VkImageView)(uintptr_t)101, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    rn_vk_image c3 = {.img = (VkImage)(uintptr_t)13, .view = (VkImageView)(uintptr_t)103, .format = RN_VK_RGBA16F,
        .fmt = VK_FORMAT_R16G16B16A16_SFLOAT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 8, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    rn_vk_image d0 = {.img = (VkImage)(uintptr_t)14, .view = (VkImageView)(uintptr_t)104, .format = RN_VK_DEPTH32,
        .fmt = VK_FORMAT_D32_SFLOAT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT, .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1};
    const rn_vk_target sparseTargets[4] = {{0}, {.image = &c1}, {0}, {.image = &c3}};
    const rn_vk_depth_target dtarget = {.image = &d0};
    const rn_vk_draw draw = {.pipe = rpStrip, .vertex_count = 3, .instance_count = 1};
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &draw, 1) == 0);
    assert(tier1Mock.lastFbAttCount == 3 && tier1Mock.lastFbViews[0] == c1.view &&
           tier1Mock.lastFbViews[1] == c3.view && tier1Mock.lastFbViews[2] == d0.view);
    // Mismatched sparse slot returns 5.
    const rn_vk_target wrongTargets[4] = {{.image = &c1}, {0}, {0}, {.image = &c3}};
    assert(rn_vk_render_pass_attachments(batch, wrongTargets, 4, &dtarget, &draw, 1) == 5);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, rpStrip);
    rn_vk_render_destroy(&svk, rpList);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

static struct {
    unsigned dynCalls;
    VkDynamicState lastDynStates[24];
    uint32_t lastDynCount;
    VkBool32 lastPrimRestart;
    VkPrimitiveTopology topo[4];
    VkBool32 primRestart[4];
    VkCullModeFlags cull[4];
    VkFrontFace face[4];
    VkBool32 depthTest[4], depthWrite[4], stencilTest[4];
    VkCompareOp depthCmp[4];
    uint32_t stencilCmpMask[4], stencilWriteMask[4];
    unsigned drawIdx;
} dynMock;

static VkResult dyn_create_gp(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *a, VkPipeline *o) {
    (void)d; (void)c; (void)n; (void)a;
    dynMock.lastPrimRestart = info->pInputAssemblyState->primitiveRestartEnable;
    dynMock.lastDynCount = info->pDynamicState ? info->pDynamicState->dynamicStateCount : 0;
    for (uint32_t i = 0; i < dynMock.lastDynCount && i < 24; i++)
        dynMock.lastDynStates[i] = info->pDynamicState->pDynamicStates[i];
    *o = (VkPipeline)(uintptr_t)42;
    return VK_SUCCESS;
}
static void dyn_set_cull(VkCommandBuffer cb, VkCullModeFlags m) { (void)cb; if (dynMock.drawIdx < 4) dynMock.cull[dynMock.drawIdx] = m; dynMock.dynCalls++; }
static void dyn_set_face(VkCommandBuffer cb, VkFrontFace f) { (void)cb; if (dynMock.drawIdx < 4) dynMock.face[dynMock.drawIdx] = f; dynMock.dynCalls++; }
static void dyn_set_topo(VkCommandBuffer cb, VkPrimitiveTopology t) { (void)cb; if (dynMock.drawIdx < 4) dynMock.topo[dynMock.drawIdx] = t; dynMock.dynCalls++; }
static void dyn_set_restart(VkCommandBuffer cb, VkBool32 e) { (void)cb; if (dynMock.drawIdx < 4) dynMock.primRestart[dynMock.drawIdx] = e; dynMock.dynCalls++; }
static void dyn_set_dtest(VkCommandBuffer cb, VkBool32 e) { (void)cb; if (dynMock.drawIdx < 4) dynMock.depthTest[dynMock.drawIdx] = e; dynMock.dynCalls++; }
static void dyn_set_dwrite(VkCommandBuffer cb, VkBool32 e) { (void)cb; if (dynMock.drawIdx < 4) dynMock.depthWrite[dynMock.drawIdx] = e; dynMock.dynCalls++; }
static void dyn_set_dcmp(VkCommandBuffer cb, VkCompareOp op) { (void)cb; if (dynMock.drawIdx < 4) dynMock.depthCmp[dynMock.drawIdx] = op; dynMock.dynCalls++; }
static void dyn_set_stest(VkCommandBuffer cb, VkBool32 e) { (void)cb; if (dynMock.drawIdx < 4) dynMock.stencilTest[dynMock.drawIdx] = e; dynMock.dynCalls++; }
static void dyn_set_sop(VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp fa, VkStencilOp p, VkStencilOp df, VkCompareOp op) {
    (void)cb; (void)f; (void)fa; (void)p; (void)df; (void)op; dynMock.dynCalls++;
}
static void dyn_set_scm(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t m) {
    (void)cb; if ((f & VK_STENCIL_FACE_FRONT_BIT) && dynMock.drawIdx < 4) dynMock.stencilCmpMask[dynMock.drawIdx] = m; dynMock.dynCalls++;
}
static void dyn_set_swm(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t m) {
    (void)cb; if ((f & VK_STENCIL_FACE_FRONT_BIT) && dynMock.drawIdx < 4) dynMock.stencilWriteMask[dynMock.drawIdx] = m; dynMock.dynCalls++;
}
static void dyn_draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    (void)cb; (void)vc; (void)ic; (void)fv; (void)fi; dynMock.drawIdx++;
}
static int dyn_has_state(VkDynamicState s) {
    for (uint32_t i = 0; i < dynMock.lastDynCount; i++) if (dynMock.lastDynStates[i] == s) return 1;
    return 0;
}

static void test_dynamic_render_state_and_pipecache(void) {
    memset(&dynMock, 0, sizeof(dynMock));
    rn_vk dvk;
    init_slab_mock_vk(&dvk);
    dvk.eds = 1;
    dvk.eds2 = 1;
    dvk.dynamicRenderState = 1;
    dvk.dynamicPrimRestart = 1;
    dvk.CreateShaderModule = t1_create_shader; dvk.DestroyShaderModule = t1_destroy_shader;
    dvk.CreateDescriptorSetLayout = t1_create_dsl; dvk.DestroyDescriptorSetLayout = t1_destroy_dsl;
    dvk.CreatePipelineLayout = t1_create_pl; dvk.DestroyPipelineLayout = t1_destroy_pl;
    dvk.CreateRenderPass = t1_create_rp; dvk.DestroyRenderPass = t1_destroy_rp;
    dvk.CreateGraphicsPipelines = dyn_create_gp; dvk.DestroyPipeline = t1_destroy_pipe;
    dvk.CreateFramebuffer = t1_create_fb; dvk.DestroyFramebuffer = t1_destroy_fb;
    dvk.CreateDescriptorPool = t1_create_dp; dvk.DestroyDescriptorPool = t1_destroy_dp;
    dvk.ResetDescriptorPool = t1_reset_dp; dvk.AllocateDescriptorSets = t1_alloc_ds;
    dvk.CmdBeginRenderPass = t1_noop_begin_rp; dvk.CmdEndRenderPass = t1_noop_end_rp;
    dvk.CmdBindPipeline = t1_noop_bind_pipe; dvk.CmdBindDescriptorSets = t1_noop_bind_ds;
    dvk.CmdSetViewport = t1_noop_vp; dvk.CmdSetScissor = t1_noop_sc;
    dvk.CmdSetBlendConstants = t1_noop_bc; dvk.CmdSetStencilReference = t1_noop_sr;
    dvk.CmdSetDepthBias = t1_noop_db; dvk.CmdDraw = dyn_draw;
    dvk.CmdSetCullModeEXT = dyn_set_cull;
    dvk.CmdSetFrontFaceEXT = dyn_set_face;
    dvk.CmdSetPrimitiveTopologyEXT = dyn_set_topo;
    dvk.CmdSetPrimitiveRestartEnableEXT = dyn_set_restart;
    dvk.CmdSetDepthTestEnableEXT = dyn_set_dtest;
    dvk.CmdSetDepthWriteEnableEXT = dyn_set_dwrite;
    dvk.CmdSetDepthCompareOpEXT = dyn_set_dcmp;
    dvk.CmdSetStencilTestEnableEXT = dyn_set_stest;
    dvk.CmdSetStencilOpEXT = dyn_set_sop;
    dvk.CmdSetStencilCompareMask = dyn_set_scm;
    dvk.CmdSetStencilWriteMask = dyn_set_swm;
    assert(rn_vk_supports_dynamic_render_state(&dvk));
    assert(rn_vk_supports_dynamic_prim_restart(&dvk));

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc rdesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .depth_stencil_format = RN_VK_DEPTH32_STENCIL8, .dynamic_state = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp = rn_vk_render_create(&dvk, &rdesc);
    assert(rp && rp->dynamicState && rp->dynamicPrimRestart);
    assert(dynMock.lastPrimRestart == VK_FALSE);
    assert(dyn_has_state(VK_DYNAMIC_STATE_CULL_MODE_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_FRONT_FACE_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_STENCIL_OP_EXT));
    assert(dyn_has_state(VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK));
    assert(dyn_has_state(VK_DYNAMIC_STATE_STENCIL_WRITE_MASK));

    rn_vk_image c0 = {.img = (VkImage)(uintptr_t)21, .view = (VkImageView)(uintptr_t)121, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    rn_vk_image ds0 = {.img = (VkImage)(uintptr_t)22, .view = (VkImageView)(uintptr_t)122, .format = RN_VK_DEPTH32_STENCIL8,
        .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 8, .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1};
    const rn_vk_target tg = {.image = &c0};
    const rn_vk_depth_target dt = {.image = &ds0};
    const rn_vk_draw draws[2] = {
        {
            .pipe = rp, .vertex_count = 4, .instance_count = 1, .has_dyn_state = 1,
            .dyn_topology = 4, .dyn_cull_mode = 2, .dyn_front_cw = 0,
            .dyn_depth = {.depth_compare = VK_COMPARE_OP_LESS, .depth_write = 1, .stencil_test = 1,
                          .front = {.compare = VK_COMPARE_OP_EQUAL, .read_mask = 0x55, .write_mask = 0xaa}},
        },
        {
            .pipe = rp, .vertex_count = 3, .instance_count = 1, .has_dyn_state = 1,
            .dyn_topology = 3, .dyn_cull_mode = 1, .dyn_front_cw = 1,
            .dyn_depth = {.depth_compare = VK_COMPARE_OP_ALWAYS, .depth_write = 0, .stencil_test = 0,
                          .front = {.compare = VK_COMPARE_OP_ALWAYS, .read_mask = 0xff, .write_mask = 0x00}},
        },
    };
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&dvk);
    assert(batch && rn_vk_render_pass_attachments(batch, &tg, 1, &dt, draws, 2) == 0);
    assert(dynMock.drawIdx == 2);
    assert(dynMock.topo[0] == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP && dynMock.primRestart[0] == VK_TRUE);
    assert(dynMock.cull[0] == VK_CULL_MODE_BACK_BIT && dynMock.face[0] == VK_FRONT_FACE_COUNTER_CLOCKWISE);
    assert(dynMock.depthTest[0] == VK_TRUE && dynMock.depthWrite[0] == VK_TRUE && dynMock.depthCmp[0] == VK_COMPARE_OP_LESS);
    assert(dynMock.stencilTest[0] == VK_TRUE && dynMock.stencilCmpMask[0] == 0x55 && dynMock.stencilWriteMask[0] == 0xaa);
    assert(dynMock.topo[1] == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST && dynMock.primRestart[1] == VK_FALSE);
    assert(dynMock.cull[1] == VK_CULL_MODE_FRONT_BIT && dynMock.face[1] == VK_FRONT_FACE_CLOCKWISE);
    assert(dynMock.depthTest[1] == VK_TRUE && dynMock.depthWrite[1] == VK_FALSE && dynMock.depthCmp[1] == VK_COMPARE_OP_ALWAYS);
    assert(dynMock.stencilTest[1] == VK_FALSE && dynMock.stencilCmpMask[1] == 0xff && dynMock.stencilWriteMask[1] == 0x00);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&dvk, rp);

    // Per-app pipeline cache path contains sanitized progname and distinct legacy fallback.
    char ppath[1024], lpath[1024];
    pipecache_paths(ppath, sizeof(ppath), lpath, sizeof(lpath));
    assert(strstr(ppath, "rednavi-pipecache-") != NULL && strstr(ppath, ".bin") != NULL);
    assert(strstr(ppath, "metal_pipeline_test") != NULL);
    assert(strcmp(ppath, lpath) != 0);

    pthread_mutex_destroy(&dvk.slabLock);
    pthread_mutex_destroy(&dvk.retireLock);
    pthread_mutex_destroy(&dvk.renderPoolLock);
    pthread_mutex_destroy(&dvk.submitLock);
}

static VkResult test_mock_create_sampler(VkDevice d, const VkSamplerCreateInfo *ci,
                                         const VkAllocationCallbacks *a, VkSampler *out) {
    (void)d; (void)ci; (void)a;
    *out = (VkSampler)(uintptr_t)(++slabMock.mems);
    return VK_SUCCESS;
}
static void test_mock_destroy_sampler(VkDevice d, VkSampler s, const VkAllocationCallbacks *a) {
    (void)d; (void)s; (void)a;
    slabMock.freedMems++;
}

static void test_small_buffer_and_upload_cache(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    slabMock.reqSize = 256;
    slabMock.reqAlign = 256;

    // Slab-backed small buffers (b->mem == NULL, b->slab != NULL) must hit bufCache and return zeroed.
    rn_vk_buffer *small = rn_vk_buffer_create(&svk, 64);
    assert(small && small->slab && !small->mem && slabMock.mems == 1 && slabMock.bufs == 1);
    memset(rn_vk_buffer_contents(small), 0xa5, small->size);
    rn_vk_buffer_destroy(&svk, small);
    assert(svk.bufCacheCount == 1);

    rn_vk_buffer *reused = rn_vk_buffer_create(&svk, 64);
    assert(reused == small && slabMock.mems == 1 && slabMock.bufs == 1 && svk.bufCacheCount == 0);
    const uint8_t *bytes = rn_vk_buffer_contents(reused);
    for (size_t i = 0; i < reused->size; i++) assert(bytes[i] == 0);
    rn_vk_buffer_destroy(&svk, reused);

    // Non-power-of-two upload buffers reuse uploadCache via power-of-two size class.
    rn_vk_buffer *up = rn_vk_upload_acquire(&svk, 80);
    assert(up && up->size == 256 && slabMock.mems == 1);
    rn_vk_upload_release(&svk, up);
    rn_vk_buffer *upAgain = rn_vk_upload_acquire(&svk, 80);
    assert(upAgain == up && slabMock.mems == 1);
    rn_vk_upload_release(&svk, upAgain);

    assert(image_cache_purge(&svk) == 1);
    assert(svk.bufCacheCount == 0 && svk.bufCacheBytes == 0 && slabMock.freedMems == 1);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

static int test_all_dead_helper(uint32_t sid) { (void)sid; return 0; }

static void test_stage_pool_sub_mb_and_lazy_zero(void) {
    unsetenv("RN_VK_SURFACE_RECYCLE");
    unsetenv("RN_VK_DISABLE_IMAGE_CACHE");
    configure_vk_env();
    rn_vk_set_surface_alive(NULL);

    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;

    // 1. Sub-1 MiB staging buffers above RN_VK_BUF_SLAB_MAX (e.g. 640 KiB) enter stagePool.
    const size_t subMbBytes = RN_VK_BUF_SLAB_MAX + (128u << 10);
    slabMock.reqSize = subMbBytes;
    slabMock.reqAlign = 4096;
    rn_vk_buffer *st = rn_vk_buffer_create(&svk, subMbBytes);
    assert(st && stage_pool_put(&svk, st) == 1 && svk.stagePoolBytes == subMbBytes);
    assert(stage_take_recycled(&svk, subMbBytes) == st && svk.stagePoolBytes == 0);
    rn_vk_buffer_destroy(&svk, st);

    // 2. Recycling a dead surface keeps stageNeedsZero=1 lazily until CPU requests staging.
    uint8_t stageBuf[96];
    memset(stageBuf, 0x5a, sizeof(stageBuf));
    rn_vk_image *donor = cached_surface(0, 16, sizeof(stageBuf));
    donor->surfId = 7001;
    donor->stage->map = stageBuf;
    rn_vk_image_destroy(&svk, donor);

    rn_vk_set_surface_alive(test_all_dead_helper);
    rn_vk_image *fresh = rn_vk_image_create_surface_plane(&svk, RN_VK_BGRA8, 3, 6, 7002, 0, 16);
    assert(fresh == donor && fresh->stageNeedsZero == 1 && fresh->dirty == 1);
    assert(stageBuf[0] == 0x5a);
    uint8_t *freshBytes = rn_vk_image_staging(fresh);
    assert(freshBytes == stageBuf && fresh->stageNeedsZero == 0);
    for (size_t i = 0; i < sizeof(stageBuf); i++) assert(freshBytes[i] == 0);
    rn_vk_set_surface_alive(NULL);
    fresh->allocationBytes = RN_VK_IMAGE_CACHE_BYTES + 4096;
    free(fresh->stage);
    fresh->stage = NULL;
    rn_vk_image_destroy(&svk, fresh);
    assert(image_cache_purge(&svk) >= 0);

    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

static void test_sampler_cache(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.CreateSampler = test_mock_create_sampler;
    svk.DestroySampler = test_mock_destroy_sampler;
    svk.mirrorClampToEdge = VK_TRUE;
    svk.maxAnisotropy = 16.0f;

    rn_vk_sampler_desc a = {.min_filter = 1, .mag_filter = 1, .mip_filter = 0, .address = {1, 1, 1}, .lod_min = -0.0f, .lod_max = 1000.0f, .max_anisotropy = 1.0f};
    rn_vk_sampler_desc b = {.min_filter = 1, .mag_filter = 1, .mip_filter = 0, .address = {1, 1, 1}, .lod_min = 0.0f, .lod_max = 4.0f, .max_anisotropy = 0.0f};
    rn_vk_sampler *sa = rn_vk_sampler_create(&svk, &a);
    rn_vk_sampler *sb = rn_vk_sampler_create(&svk, &b);
    assert(sa && sb == sa && sa->refs == 2 && slabMock.mems == 1);
    rn_vk_sampler_destroy(&svk, sb);
    assert(sa->refs == 1 && slabMock.freedMems == 0);
    rn_vk_sampler_destroy(&svk, sa);
    assert(sa->refs == 0 && slabMock.freedMems == 0);
    rn_vk_sampler *sc = rn_vk_sampler_create(&svk, &a);
    assert(sc == sa && sc->refs == 1 && slabMock.mems == 1);
    rn_vk_sampler_destroy(&svk, sc);
    sampler_cache_clear(&svk);
    assert(slabMock.freedMems == 1);

    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

#ifdef __APPLE__
static void test_async_reclaim_drain(void) {
    gpu.timeout = 0;
    gpu.reject = 0;
    gpu.recovery_result = VK_SUCCESS;

    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.slabInit = 0; // Force dedicated VkDeviceMemory on smallBuf so buffer_try_cache accepts it.
    vk.CreateCommandPool = create_pool;
    vk.QueueSubmit = submit;
    vk.WaitForFences = wait_fence;
    vk.CreateFence = create_fence;
    vk.DestroyFence = destroy_fence;
    vk.ResetFences = reset_fence;
    vk.AllocateCommandBuffers = allocate_buffer;
    vk.BeginCommandBuffer = begin_buffer;
    vk.EndCommandBuffer = end_buffer;
    vk.FreeCommandBuffers = free_buffer;
    vk.DestroyFramebuffer = destroy_framebuffer;
    vk.ResetDescriptorPool = reset_pool;
    vk.DestroyDescriptorPool = destroy_pool;
    vk.reclaimQueue = dispatch_queue_create("org.rednavi.vk.test.reclaim",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    assert(vk.reclaimQueue);

    slabMock.reqSize = 4096;
    slabMock.reqAlign = 256;
    rn_vk_buffer *smallBuf = rn_vk_buffer_create(&vk, 512);
    assert(smallBuf && smallBuf->map && !smallBuf->externalHost && !smallBuf->deviceLocal && smallBuf->mem);
    const unsigned memsAfterSmall = slabMock.mems;

    slabMock.reqSize = RN_VK_BUF_SLAB_MAX + 4096;
    rn_vk_buffer *largeBuf = rn_vk_buffer_create(&vk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(largeBuf && largeBuf->mem && slabMock.mems == memsAfterSmall + 1 && slabMock.freedMems == 0);

    rn_vk_render_batch *batch = record_frame(&vk);
    assert(batch && !rn_vk_render_batch_submit(batch));
    const unsigned inFlight = (unsigned)(uintptr_t)batch->fence;

    rn_vk_buffer_destroy(&vk, smallBuf);
    rn_vk_buffer_destroy(&vk, largeBuf);
    assert(slabMock.freedMems == 0);

    signal_fence(inFlight);
    assert(!rn_vk_render_batch_retire(batch));

    // Small buffer must be immediately available in vk.bufCache with zero new VkDeviceMemory allocation.
    rn_vk_buffer *reused = rn_vk_buffer_create(&vk, 512);
    assert(reused == smallBuf && slabMock.mems == memsAfterSmall + 1);

    // Large buffer unmap/free is offloaded to vk.reclaimQueue and completes on drain.
    dispatch_sync(vk.reclaimQueue, ^{});
    assert(slabMock.freedMems == 1);

    vk.closing = 1;
    dispatch_release(vk.reclaimQueue);
    vk.reclaimQueue = NULL;
    reused->map = NULL;
    buffer_destroy_now(&vk, reused);
    assert(slabMock.freedMems == 2);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
}
#endif

int main(void) {
    alarm(15); // a missing wakeup must fail the test in CI
    rn_vk vk = {.QueueSubmit = submit, .WaitForFences = wait_fence,
        .CreateFence = create_fence, .DestroyFence = destroy_fence, .ResetFences = reset_fence, .EndCommandBuffer = end_buffer,
        .FreeCommandBuffers = free_buffer, .DestroyFramebuffer = destroy_framebuffer,
        .ResetDescriptorPool = reset_pool, .DestroyDescriptorPool = destroy_pool};
    vk.AllocateCommandBuffers = allocate_buffer;
    vk.BeginCommandBuffer = begin_buffer;
    vk.CmdCopyImageToBuffer = copy_to_buffer;
    if (rn_profile_start()) {
        vk.readbackQueries = (VkQueryPool)(uintptr_t)1;
        vk.CmdResetQueryPool = reset_queries;
        vk.CmdWriteTimestamp = timestamp;
        vk.GetQueryPoolResults = read_queries;
        vk.timestampMask = (UINT64_C(1) << 36) - 1;
        vk.timestampPeriod = 2.5f;
    }
    assert(!pthread_mutex_init(&vk.submitLock, NULL));
    assert(!pthread_mutex_init(&vk.renderPoolLock, NULL));
    assert(!pthread_mutex_init(&vk.retireLock, NULL));
    vk.retireInit = 1;
    unsetenv("RN_VK_DISABLE_DESCRIPTOR_CACHE");
    test_order(&vk);
    test_retirement(&vk, 1);
    unsigned waits = gpu.waits;
    gpu.reject = 1;
    worker_args failed = {.vk = &vk};
    finish_batch(&failed);
    assert(failed.result == 2 && gpu.waits == waits && vk.submitted == 3);
    assert(gpu.discarded == 2 && !vk.renderPoolCache[0][0].handle);
    gpu.reject = 0;
    test_retirement(&vk, 0);
    assert(vk.renderPoolCache[0][0].handle && vk.submitted == 4);
    assert(query_reads == (vk.readbackQueries ? 2u : 0u));
    test_surface_rows();
    test_rows_sample_equal();
    test_surface_seed();
    test_surface_seed_audit();
    test_damage_upload(&vk);
    test_surface_cache(&vk);
    test_slab_suballoc();
    test_small_buffer_and_upload_cache();
    test_stage_pool_sub_mb_and_lazy_zero();
    test_sampler_cache();
    test_batched_host_copy();
    test_render_fixes();
    test_ms_patch_and_shared_vram();
    test_deferred_destroy_while_in_flight(&vk);
    test_frame_ring(&vk);
    test_bounce_transfer();
    test_host_writeback();
    test_profile_deadline();
    test_tier1_vk_features();
    test_dynamic_render_state_and_pipecache();
#ifdef __APPLE__
    test_async_reclaim_drain();
#endif
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    puts("mock frame ring, fence ordering, quarantine, recovery and IOSurface damage: PASS");
    return 0;
}
