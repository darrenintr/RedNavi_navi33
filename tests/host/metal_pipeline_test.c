// Drive the real Vulkan submission and batch cleanup paths with a queue whose
// fences advance only when the test releases them. No ICD or GPU is opened.
#include "../../RedNaviMTL/rn_vk.c"
#include "../../RedNaviMTL/rn_surface_rows.h"
#include <assert.h>

static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned created, pending, signaled, waits, drains, freed, destroyed, reset, discarded;
    int timeout, reject;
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
    assert((uintptr_t)fence > gpu.pending);
    gpu.pending = (unsigned)(uintptr_t)fence;
    return VK_SUCCESS;
}

static VkResult wait_fence(VkDevice dev, uint32_t count, const VkFence *fence, VkBool32 all, uint64_t timeout) {
    (void)dev;
    assert(count == 1 && all && timeout == 8000000000ull && (uintptr_t)*fence <= gpu.pending);
    pthread_mutex_lock(&gpu.lock);
    gpu.waits++;
    pthread_cond_broadcast(&gpu.changed);
    while (!gpu.timeout && gpu.signaled < (uintptr_t)*fence)
        pthread_cond_wait(&gpu.changed, &gpu.lock);
    pthread_mutex_unlock(&gpu.lock);
    return gpu.timeout ? VK_TIMEOUT : VK_SUCCESS;
}

static VkResult drain(VkQueue q) {
    (void)q;
    pthread_mutex_lock(&gpu.lock);
    gpu.drains++;
    pthread_cond_broadcast(&gpu.changed);
    while (gpu.signaled < gpu.pending) pthread_cond_wait(&gpu.changed, &gpu.lock);
    pthread_mutex_unlock(&gpu.lock);
    return VK_SUCCESS;
}

static void assert_idle(void) { assert(gpu.signaled == gpu.pending); }
static VkResult allocate_buffer(VkDevice dev, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out) {
    (void)dev; assert(info->commandBufferCount == 1);
    *out = (VkCommandBuffer)(uintptr_t)1;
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
    (void)dev; (void)pool;
    assert_idle(); assert(count == 1 && *cb); gpu.freed++;
}
static void destroy_framebuffer(VkDevice dev, VkFramebuffer fb, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert_idle(); assert(fb); gpu.destroyed++;
}
static void destroy_fence(VkDevice dev, VkFence fence, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert_idle(); assert(fence);
}
static VkResult reset_pool(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
    (void)dev; (void)flags;
    assert_idle(); assert(pool); gpu.reset++; return VK_SUCCESS;
}
static void destroy_pool(VkDevice dev, VkDescriptorPool pool, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert_idle(); assert(pool); gpu.discarded++;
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
    unsigned waits = gpu.waits, drains = gpu.drains;
    worker_args work = {.vk = vk};
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, finish_batch, &work));
    pthread_mutex_lock(&gpu.lock);
    while (gpu.waits == waits || (timeout && gpu.drains == drains))
        pthread_cond_wait(&gpu.changed, &gpu.lock);
    // QueueSubmit has returned. GPU work is still pending even after timeout.
    assert(gpu.signaled < gpu.pending && gpu.freed == retired && gpu.destroyed == retired);
    assert(gpu.reset == resets && gpu.discarded == discarded);
    assert(pthread_mutex_trylock(&vk->submitLock) == EBUSY);
    gpu.signaled = gpu.pending;
    pthread_cond_broadcast(&gpu.changed);
    pthread_mutex_unlock(&gpu.lock);
    assert(!pthread_join(worker, NULL));
    assert(work.result == (timeout ? 3 : 0));
    assert(gpu.drains == drains + timeout && gpu.freed == retired + 1 && gpu.destroyed == gpu.freed);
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

static void test_surface_rows(void) {
    unsigned char surface[] = {1, 2, 99, 3, 4, 99};
    unsigned char mirror[] = {1, 2, 3, 4};
    rn_row_times times = {0};
    assert(!rn_copy_texture_rows(mirror, 2, surface, 3, 2, 2, 1, &times));
    surface[4]++; // writer changes pixels without a seed change
    assert(rn_copy_texture_rows(mirror, 2, surface, 3, 2, 2, 1, &times) == 2 && mirror[3] == 5);
    mirror[0]++;
    assert(rn_copy_texture_rows(surface, 3, mirror, 2, 2, 2, 0, NULL) == 4);
    assert(surface[0] == 2 && surface[2] == 99 && surface[5] == 99);
    assert(rn_copy_texture_rows(mirror, 2, (uint8_t[]){1, 2, 3, 4}, 2, 2, 2, 1, NULL) == 4);
}

int main(void) {
    alarm(15); // a missing wakeup must fail the test in CI
    rn_vk vk = {.QueueSubmit = submit, .WaitForFences = wait_fence, .QueueWaitIdle = drain,
        .CreateFence = create_fence, .DestroyFence = destroy_fence, .EndCommandBuffer = end_buffer,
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
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    puts("mock fence ordering, retirement, timeout recovery and IOSurface rows: PASS");
    return 0;
}
