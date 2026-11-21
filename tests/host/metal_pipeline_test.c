// Drive the real Vulkan submission and batch cleanup paths with a queue whose
// fences advance only when the test releases them. No ICD or GPU is opened.
#include "../../RedNaviMTL/rn_vk.c"
#include "../../RedNaviMTL/rn_surface_rows.h"
#include "../../RedNaviMTL/rn_surface_seed.h"
#include <assert.h>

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

    // The second frame can be recorded and accepted while the first wait blocks.
    rn_vk_render_batch *second = record_frame(vk);
    assert(second->pool != first_pool && rn_vk_render_batch_submit(second) == 0 && submissions == 2);
    assert(!rn_vk_render_batch_begin_async(vk));
    signal_fence(first_fence);
    assert(!pthread_join(worker, NULL) && work.result == 0 && gpu.freed == freed + 1);
    assert(vk->submitted - vk->completed == 1);
    rn_vk_render_batch *recycled = record_frame(vk);
    assert(recycled->pool == first_pool);
    rn_vk_render_batch_abort(recycled);
    signal_fence(gpu.pending);
    assert(!rn_vk_render_batch_retire(second));

    gpu.reject = 1;
    assert(rn_vk_render_batch_submit(record_frame(vk)) == 2 && submissions == 2);
    gpu.reject = 0;
    assert(!vk->frameSlots);

    rn_vk_render_batch *late = record_frame(vk);
    assert(!rn_vk_render_batch_submit(late) && submissions == 3);
    signal_fence(gpu.pending);
    gpu.timeout = 1;
    assert(rn_vk_render_batch_retire(late) == 3 && !vk->frameSlots && !rn_vk_device_failed(vk));

    rn_vk_render_batch *stuck = record_frame(vk);
    assert(!rn_vk_render_batch_submit(stuck) && submissions == 4);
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
    // Small host-visible buffers reuse a single cached GTT slab and keep disjoint aligned offsets.
    slabMock.reqSize = 64 * 1024;
    slabMock.reqAlign = 256;
    rn_vk_buffer *b0 = rn_vk_buffer_create(&svk, 64 * 1024);
    rn_vk_buffer *b1 = rn_vk_buffer_create(&svk, 64 * 1024);
    rn_vk_buffer *b2 = rn_vk_buffer_create(&svk, 64 * 1024);
    assert(b0 && b1 && b2 && slabMock.mems == 1 && slabMock.maps == 1);
    assert(slabMock.lastAllocSize == RN_VK_BUF_SLAB_BYTES && slabMock.lastAllocType == 1);
    assert(b0->slab == b1->slab && b1->slab == b2->slab);
    assert(b0->slabRegion.offset == 0 && b1->slabRegion.offset == 64 * 1024 && b2->slabRegion.offset == 128 * 1024);
    assert((uint8_t *)b1->map == (uint8_t *)b0->map + 64 * 1024);

    // Oversized buffers (> RN_VK_BUF_SLAB_MAX) bypass the slab pool cleanly.
    slabMock.reqSize = RN_VK_BUF_SLAB_MAX + 4096;
    rn_vk_buffer *big = rn_vk_buffer_create(&svk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(big && !big->slab && slabMock.mems == 2 && slabMock.lastAllocType == 1);
    rn_vk_buffer_destroy(&svk, big);
    assert(slabMock.freedMems == 1);

    // Fill slab #1 and spill into slab #2, then verify empty-slab retention keeps at most 1 idle slab.
    slabMock.reqSize = RN_VK_BUF_SLAB_MAX;
    const unsigned cap = (unsigned)((RN_VK_BUF_SLAB_BYTES - 3 * 64 * 1024) / RN_VK_BUF_SLAB_MAX);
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

    // 2. Sampler NotMipmapped forces LOD 0; compareFunction enables compare.
    rn_vk_sampler_desc sd = {.min_filter = 1, .mag_filter = 1, .mip_filter = 0, .lod_min = 0.0f, .lod_max = 1000.0f,
                             .compare_enable = 1, .compare_op = VK_COMPARE_OP_LESS_OR_EQUAL};
    const VkSamplerCreateInfo si = sampler_info(&sd);
    assert(si.minLod == 0.0f && si.maxLod == 0.0f && si.compareEnable == VK_TRUE && si.compareOp == VK_COMPARE_OP_LESS_OR_EQUAL);
    sd.mip_filter = 2;
    const VkSamplerCreateInfo siMip = sampler_info(&sd);
    assert(siMip.maxLod == 1000.0f);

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
    assert(gpu.discarded == 2 && !vk.renderPoolCache[0].handle);
    gpu.reject = 0;
    test_retirement(&vk, 0);
    assert(vk.renderPoolCache[0].handle && vk.submitted == 4);
    assert(query_reads == (vk.readbackQueries ? 2u : 0u));
    test_surface_rows();
    test_surface_seed();
    test_surface_seed_audit();
    test_damage_upload(&vk);
    test_surface_cache(&vk);
    test_slab_suballoc();
    test_batched_host_copy();
    test_render_fixes();
    test_deferred_destroy_while_in_flight(&vk);
    test_frame_ring(&vk);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    puts("mock frame ring, fence ordering, quarantine, recovery and IOSurface damage: PASS");
    return 0;
}
