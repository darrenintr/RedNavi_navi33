// Drive the real Vulkan submission and batch cleanup paths with a queue whose
// fences advance only when the test releases them. No ICD or GPU is opened.
#include "../../RedNaviMTL/rn_vk.c"
#include "../../RedNaviMTL/rn_surface_rows.h"
#include "../../RedNaviMTL/rn_surface_seed.h"
#include "../../RedNaviMTL/rn_ms_patch.h"
#include <assert.h>
#include <fcntl.h>

// ADA-044: completion ordering is modeled with submission sequence numbers, not
// object identities. Object ids fabricated as gpu.submissions + 1 name the sequence
// their batch's submission will receive, so "id <= gpu.completed" means "the
// submission this object belonged to has completed" whether or not its fence is a
// recycled one. Fences alone keep dense creation ids, which index the per-fence
// state: whether the fence exists and which submission it is armed for. An
// armed fence must complete before reset, and reset makes it available for reuse.
#define MOCK_FENCE_LIMIT 4096
static struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    unsigned created, submissions, completed, waits, recoveries, freed, destroyed, reset, discarded;
    unsigned fencesDestroyed;
    int timeout, reject, device_lost, loss_certain;
    VkResult recovery_result;
    unsigned char fenceExists[MOCK_FENCE_LIMIT];
    unsigned fenceSeq[MOCK_FENCE_LIMIT];
} gpu = {.lock = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};

static void mock_video_queue_families(VkPhysicalDevice physical, uint32_t *count,
                                      VkQueueFamilyProperties2 *props) {
    (void)physical;
    if (!props) {
        *count = 5;
        return;
    }
    assert(*count == 5);
    props[0].queueFamilyProperties = (VkQueueFamilyProperties){
        .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, .queueCount = 1};
    props[1].queueFamilyProperties = (VkQueueFamilyProperties){
        .queueFlags = VK_QUEUE_VIDEO_DECODE_BIT_KHR, .queueCount = 1};
    props[2].queueFamilyProperties = (VkQueueFamilyProperties){
        .queueFlags = VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT, .queueCount = 1};
    props[3].queueFamilyProperties = (VkQueueFamilyProperties){
        .queueFlags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR, .queueCount = 1};
    props[4].queueFamilyProperties = (VkQueueFamilyProperties){
        .queueFlags = VK_QUEUE_VIDEO_ENCODE_BIT_KHR, .queueCount = 1};
    ((VkQueueFamilyVideoPropertiesKHR *)props[1].pNext)->videoCodecOperations =
        VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    ((VkQueueFamilyVideoPropertiesKHR *)props[2].pNext)->videoCodecOperations =
        VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
    ((VkQueueFamilyVideoPropertiesKHR *)props[3].pNext)->videoCodecOperations =
        VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    ((VkQueueFamilyVideoPropertiesKHR *)props[4].pNext)->videoCodecOperations =
        VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
}

static void test_video_queue_selection(void) {
    rn_vk vk = {.GetPhysicalDeviceQueueFamilyProperties2 = mock_video_queue_families, .family = 0};
    int decode, encode, transfer;
    const uint32_t h264 = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
    const uint32_t vp9 = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
    const uint32_t encAv1 = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
    const uint32_t encH264 = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
    assert(rn_vk_video_queues(&vk, h264 | vp9, &decode, &transfer) == vp9);
    assert(decode == 1 && transfer == 2);
    assert(rn_vk_video_queues(&vk, h264, &decode, &transfer) == h264);
    assert(decode == 2 && transfer == 2);
    assert(!rn_vk_video_queues(&vk, 0, &decode, &transfer));
    assert(decode == -1 && transfer == 0);
    // Decode + encode negotiated together; disabled AV1 encode cannot mask a later encode family.
    assert(rn_vk_video_queues_ex(&vk, h264 | encAv1 | encH264, &decode, &encode, &transfer) == (h264 | encAv1));
    assert(decode == 2 && encode == 3 && transfer == 2);
    assert(rn_vk_video_queues_ex(&vk, h264 | encH264, &decode, &encode, &transfer) == (h264 | encH264));
    assert(decode == 2 && encode == 4 && transfer == 2);
}

static unsigned fence_id(VkFence fence) {
    const uintptr_t id = (uintptr_t)fence;
    assert(id && id < MOCK_FENCE_LIMIT);
    return (unsigned)id;
}

static VkResult create_fence(VkDevice dev, const VkFenceCreateInfo *info,
                             const VkAllocationCallbacks *allocator, VkFence *out) {
    (void)dev; (void)info; (void)allocator;
    pthread_mutex_lock(&gpu.lock);
    unsigned id = ++gpu.created;
    assert(id < MOCK_FENCE_LIMIT && !gpu.fenceExists[id]);
    gpu.fenceExists[id] = 1;
    gpu.fenceSeq[id] = 0;
    pthread_mutex_unlock(&gpu.lock);
    *out = (VkFence)(uintptr_t)id;
    return VK_SUCCESS;
}

static VkResult submit(VkQueue q, uint32_t count, const VkSubmitInfo *info, VkFence fence) {
    (void)q;
    assert((count == 1 && info->commandBufferCount == 1 && *info->pCommandBuffers) ||
           (count == 0 && fence));
    if (gpu.reject) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    pthread_mutex_lock(&gpu.lock);
    const unsigned id = fence_id(fence);
    assert(gpu.fenceExists[id] && !gpu.fenceSeq[id]);
    gpu.fenceSeq[id] = ++gpu.submissions;
    pthread_mutex_unlock(&gpu.lock);
    return VK_SUCCESS;
}

static VkResult wait_fence(VkDevice dev, uint32_t count, const VkFence *fence, VkBool32 all, uint64_t timeout) {
    (void)dev;
    pthread_mutex_lock(&gpu.lock);
    assert(count == 1 && all);
    const unsigned id = fence_id(*fence);
    const unsigned seq = gpu.fenceSeq[id];
    assert(gpu.fenceExists[id] && seq);
    VkResult result;
    if (timeout == recovery_timeout_ns) {
        gpu.recoveries++;
        result = gpu.recovery_result;
    } else {
        assert(timeout == submit_timeout_ns);
        gpu.waits++;
        result = gpu.device_lost ? VK_ERROR_DEVICE_LOST : gpu.timeout ? VK_TIMEOUT : VK_SUCCESS;
    }
    pthread_cond_broadcast(&gpu.changed);
    while (result == VK_SUCCESS && gpu.completed < seq)
        pthread_cond_wait(&gpu.changed, &gpu.lock);
    assert(gpu.fenceExists[id] && gpu.fenceSeq[id] == seq);
    pthread_mutex_unlock(&gpu.lock);
    return result;
}

static void assert_idle(void) { assert(gpu.completed == gpu.submissions); }
static VkResult allocate_buffer(VkDevice dev, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out) {
    (void)dev; assert(info->commandBufferCount == 1);
    *out = (VkCommandBuffer)(uintptr_t)(gpu.submissions + 1);
    return VK_SUCCESS;
}
static VkResult begin_buffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo *info) {
    assert(cb && info->flags == VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    return VK_SUCCESS;
}

static unsigned timestamps[2], query_reads;
static void reset_queries(VkCommandBuffer cb, VkQueryPool pool, uint32_t first, uint32_t count) {
    assert(cb && pool && (first == 0 || first == 2) && count == 2);
    timestamps[first / 2] = first;
}
static void timestamp(VkCommandBuffer cb, VkPipelineStageFlagBits stage, VkQueryPool pool, uint32_t query) {
    assert(cb && pool && query < 4 && query == timestamps[query / 2]);
    assert(stage == (query < 2 ? VK_PIPELINE_STAGE_TRANSFER_BIT :
                     query == 2 ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT));
    timestamps[query / 2]++;
}
static VkResult read_queries(VkDevice dev, VkQueryPool pool, uint32_t first, uint32_t count,
                             size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    (void)dev;
    assert_idle();
    assert((first == 0 || first == 2) && timestamps[first / 2] == first + 2);
    assert(pool && count == 2 && size == 16 && stride == 8 && flags == VK_QUERY_RESULT_64_BIT);
    uint64_t *ticks = data;
    ticks[0] = (UINT64_C(1) << 36) - 10;
    ticks[1] = 40;
    if (!first) query_reads++;
    return VK_SUCCESS;
}
static void copy_to_buffer(VkCommandBuffer cb, VkImage image, VkImageLayout layout, VkBuffer buffer,
                           uint32_t count, const VkBufferImageCopy *copies) {
    assert(cb && image && buffer && layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && count == 2);
    assert(copies[0].imageExtent.width == 3 && copies[1].imageExtent.width == 1);
}

static VkResult end_buffer(VkCommandBuffer cb) { assert(cb); return VK_SUCCESS; }
// The completion legality shared by every object the GPU may still be reading:
// the submission it belonged to has completed, or its batch was never submitted
// (the abort path, whose fabricated sequence never happens), or loss is certain
// and the GPU can no longer touch anything. In quarantine (uncertain) production
// must retain all of it.
static int completion_legal(uintptr_t object) {
    return object <= gpu.completed || object > gpu.submissions || gpu.loss_certain;
}

static void free_buffer(VkDevice dev, VkCommandPool pool, uint32_t count, const VkCommandBuffer *cb) {
    (void)dev;
    assert(count == 1 && *cb);
    if (pool) assert(completion_legal((uintptr_t)*cb));
    else assert_idle();
    gpu.freed++;
}
static void destroy_framebuffer(VkDevice dev, VkFramebuffer fb, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert(fb && completion_legal((uintptr_t)fb)); gpu.destroyed++;
}
static void destroy_fence(VkDevice dev, VkFence fence, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    // Exactly once: the fence exists (created here, not destroyed before), and the
    // submission it last carried has completed — unless the device is certainly lost.
    const unsigned id = fence_id(fence);
    pthread_mutex_lock(&gpu.lock);
    assert(gpu.fenceExists[id]);
    assert(gpu.fenceSeq[id] <= gpu.completed || gpu.loss_certain);
    gpu.fenceExists[id] = 0;
    gpu.fencesDestroyed++;
    pthread_mutex_unlock(&gpu.lock);
}
static VkResult reset_fence(VkDevice dev, uint32_t count, const VkFence *fences) {
    (void)dev;
    assert(count == 1);
    const unsigned id = fence_id(*fences);
    pthread_mutex_lock(&gpu.lock);
    assert(gpu.fenceExists[id] && gpu.fenceSeq[id]);
    assert(gpu.fenceSeq[id] <= gpu.completed);
    gpu.fenceSeq[id] = 0;
    pthread_mutex_unlock(&gpu.lock);
    return VK_SUCCESS;
}
static VkResult reset_pool(VkDevice dev, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
    (void)dev; (void)flags;
    assert(pool && (uintptr_t)pool <= gpu.completed); gpu.reset++; return VK_SUCCESS;
}
static void destroy_pool(VkDevice dev, VkDescriptorPool pool, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    assert(pool && completion_legal((uintptr_t)pool)); gpu.discarded++;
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
    batch->passes[0].framebuffer = (VkFramebuffer)(uintptr_t)(gpu.submissions + 1);
    batch->passes[0].descriptors.handle = (VkDescriptorPool)(uintptr_t)(gpu.submissions + 1);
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
    assert(gpu.completed < gpu.submissions && gpu.freed == retired && gpu.destroyed == retired);
    assert(gpu.reset == resets && gpu.discarded == discarded);
    assert(pthread_mutex_trylock(&vk->submitLock) == EBUSY);
    gpu.completed = gpu.submissions;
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
    gpu.completed = gpu.submissions;
    int executed = 0;
    for (int i = 1; i >= 0; i--) {
        assert(!wait_command(vk, "mock", fences[i], serial[i], &executed) && executed);
        assert(vk->completed == serial[1]);
        destroy_fence(vk->dev, fences[i], NULL);
    }
}

static VkResult create_pool(VkDevice dev, const VkCommandPoolCreateInfo *info,
    const VkAllocationCallbacks *allocator, VkCommandPool *pool) {
    (void)dev; (void)allocator;
    assert(info->flags == (VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT));
    *pool = (VkCommandPool)(uintptr_t)(gpu.submissions + 1);
    return VK_SUCCESS;
}

static void destroy_command_pool(VkDevice dev, VkCommandPool pool, const VkAllocationCallbacks *allocator) {
    (void)dev; (void)allocator;
    assert(pool && completion_legal((uintptr_t)pool));
}

typedef struct { rn_vk_render_batch *batch; int result; } retire_work;

static void *retire_frame(void *context) {
    retire_work *work = context;
    work->result = rn_vk_render_batch_retire(work->batch);
    return NULL;
}

static void signal_all(void) {
    pthread_mutex_lock(&gpu.lock);
    gpu.completed = gpu.submissions;
    pthread_cond_broadcast(&gpu.changed);
    pthread_mutex_unlock(&gpu.lock);
}

static void signal_fence(unsigned fence) {
    pthread_mutex_lock(&gpu.lock);
    assert(gpu.fenceExists[fence] && gpu.fenceSeq[fence]);
    if (gpu.completed < gpu.fenceSeq[fence]) gpu.completed = gpu.fenceSeq[fence];
    pthread_cond_broadcast(&gpu.changed);
    pthread_mutex_unlock(&gpu.lock);
}

static rn_vk_render_batch *record_frame(rn_vk *vk) {
    rn_vk_render_batch *frame = rn_vk_render_batch_begin_async(vk);
    assert(frame);
    frame->count = 1;
    frame->passes[0].framebuffer = (VkFramebuffer)(uintptr_t)(gpu.submissions + 1);
    frame->passes[0].descriptors.handle = (VkDescriptorPool)(uintptr_t)(gpu.submissions + 1);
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
    assert(gpu.freed == freed && gpu.completed < gpu.fenceSeq[first_fence]);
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
    signal_all();
    unsigned visible = 0;
    const rn_vk_retire_observer observer = {accepted, &visible};
    for (unsigned s = 0; s < RN_VK_FRAME_SLOTS - 1; s++) {
        assert(!rn_vk_render_batch_retire_observed(extra[s], &observer));
        assert(visible == s + 1);
    }
    visible = 0;
    rn_vk_render_batch *empty = rn_vk_render_batch_begin_async(vk);
    assert(empty && !rn_vk_render_batch_submit(empty));
    assert(!rn_vk_render_batch_retire_observed(empty, &observer) && !visible);

    const unsigned base_submissions = submissions;
    gpu.reject = 1;
    assert(rn_vk_render_batch_submit(record_frame(vk)) == 2 && submissions == base_submissions);
    gpu.reject = 0;
    assert(!vk->frameSlots);

    rn_vk_render_batch *late = record_frame(vk);
    assert(!rn_vk_render_batch_submit(late) && submissions == base_submissions + 1);
    signal_all();
    gpu.timeout = 1;
    assert(rn_vk_render_batch_retire_observed(late, &observer) == 3 && !visible);
    assert(!vk->frameSlots && !rn_vk_device_failed(vk));

    rn_vk_render_batch *stuck = record_frame(vk);
    assert(!rn_vk_render_batch_submit(stuck) && submissions == base_submissions + 2);
    freed = gpu.freed;
    gpu.recovery_result = VK_ERROR_OUT_OF_HOST_MEMORY;
    assert(rn_vk_render_batch_retire_observed(stuck, &observer) == RN_VK_UNCONFIRMED && !visible);
    assert(rn_vk_device_failed(vk) && rn_vk_device_quarantined(vk));
    assert(gpu.freed == freed && vk->frameSlots && !rn_vk_render_batch_begin(vk));
    // A confirmed recovery makes the queue idle again. The stuck async slots
    // must be released so the next frame can begin.
    gpu.timeout = 0;
    gpu.recovery_result = VK_SUCCESS;
    vk->dev = (VkDevice)(uintptr_t)1;
    vk->queue = (VkQueue)(uintptr_t)1;
    pthread_mutex_lock(&gpu.lock);
    gpu.completed = gpu.submissions + 8;
    pthread_mutex_unlock(&gpu.lock);
    assert(rn_vk_try_recover(vk) && !rn_vk_device_failed(vk) && !rn_vk_device_quarantined(vk));
    assert(!vk->frameSlots);
    rn_vk_render_batch *resumed = rn_vk_render_batch_begin_async(vk);
    assert(resumed);
    rn_vk_render_batch_abort(resumed);
    pthread_mutex_lock(&gpu.lock);
    gpu.completed = gpu.submissions;
    pthread_mutex_unlock(&gpu.lock);
    free(stuck);
    rn_vk_observe_submits(previous);
}

// ADA-031: the fence outcome must distinguish uncertain hardware access (quarantine,
// objects retained) from certain device loss (objects reclaimed, because the GPU can
// no longer touch them).  The quarantine half is covered at the end of test_frame_ring;
// this exercises both device-loss variants and asserts the opposite reclamation behavior.
static void device_loss_vk(rn_vk *vk) {
    memset(vk, 0, sizeof(*vk));
    vk->QueueSubmit = submit;
    vk->WaitForFences = wait_fence;
    vk->CreateFence = create_fence;
    vk->DestroyFence = destroy_fence;
    vk->ResetFences = reset_fence;
    vk->EndCommandBuffer = end_buffer;
    vk->FreeCommandBuffers = free_buffer;
    vk->DestroyFramebuffer = destroy_framebuffer;
    vk->ResetDescriptorPool = reset_pool;
    vk->DestroyDescriptorPool = destroy_pool;
    vk->AllocateCommandBuffers = allocate_buffer;
    vk->BeginCommandBuffer = begin_buffer;
    vk->CreateCommandPool = create_pool;
    vk->DestroyCommandPool = destroy_command_pool;
    assert(!pthread_mutex_init(&vk->recordLock, NULL));
    assert(!pthread_mutex_init(&vk->submitLock, NULL));
    assert(!pthread_mutex_init(&vk->renderPoolLock, NULL));
    assert(!pthread_mutex_init(&vk->retireLock, NULL));
    vk->retireInit = 1;
}

static void device_loss_once(rn_vk *vk, int direct, unsigned *recoveries_before) {
    gpu.timeout = !direct;
    gpu.device_lost = direct;
    gpu.loss_certain = 1;
    gpu.recovery_result = VK_ERROR_DEVICE_LOST;
    *recoveries_before = gpu.recoveries;
    rn_vk_render_batch *batch = record_frame(vk);
    assert(batch && rn_vk_render_batch_submit(batch) == 0);
    const unsigned freed = gpu.freed;
    assert(rn_vk_render_batch_retire(batch) == 3);
    // The status is a certain loss, not an uncertainty: no quarantine, no UNCONFIRMED,
    // and the objects are reclaimed rather than retained for process teardown.
    assert(rn_vk_device_failed(vk) && !rn_vk_device_quarantined(vk));
    assert(gpu.freed == freed + 1);
    assert(!rn_vk_render_batch_begin_async(vk));   // a failed device admits no new work
    gpu.device_lost = 0;
    gpu.loss_certain = 0;
    gpu.timeout = 0;
}

// ADA-044: one completion and one retirement per submission, across the fence
// cache. ResetFences succeeds in this mock, so a completed batch's fence is cached
// at retirement and the next batch must reuse the same handle; the recycled fence
// then carries a new submission sequence, and teardown destroys it exactly once.
static void test_fence_recycle(void) {
    rn_vk *vk = calloc(1, sizeof(*vk));
    assert(vk);
    device_loss_vk(vk);

    rn_vk_render_batch *first = record_frame(vk);
    assert(rn_vk_render_batch_submit(first) == 0);
    const unsigned id = fence_id(first->fence);
    const unsigned seq = gpu.fenceSeq[id];
    const unsigned destroyed = gpu.fencesDestroyed;
    const unsigned freed = gpu.freed;
    assert(seq && seq == gpu.submissions);
    signal_fence(id);
    assert(rn_vk_render_batch_retire(first) == 0);
    // Retired and completed: the fence returns to the cache, it is not destroyed.
    assert(gpu.fenceExists[id] && !gpu.fenceSeq[id] && gpu.freed == freed + 1);

    rn_vk_render_batch *second = record_frame(vk);
    assert(rn_vk_render_batch_submit(second) == 0);
    // The cache handed the same handle to the new submission — the reuse path runs.
    // (first was freed by its retirement: compare the captured id, not its memory.)
    assert(fence_id(second->fence) == id);
    assert(gpu.fenceSeq[id] == seq + 1 && gpu.fenceSeq[id] == gpu.submissions);
    // The recycled fence is in flight again: the completion marker is behind it.
    assert(gpu.completed < gpu.fenceSeq[id]);
    signal_fence(id);
    assert(rn_vk_render_batch_retire(second) == 0);
    assert(vk->submitted == 2 && vk->completed == 2 && !vk->frameSlots);
    assert(gpu.fenceExists[id] && !gpu.fenceSeq[id] && gpu.freed == freed + 2);
    assert(gpu.fencesDestroyed == destroyed);
    rn_vk_close(vk);
    assert(!gpu.fenceExists[id] && gpu.fencesDestroyed == destroyed + 1);
}

static void test_device_loss_reclaim(void) {
    rn_vk direct;
    device_loss_vk(&direct);
    unsigned recoveries = 0;
    device_loss_once(&direct, 1, &recoveries);
    // A first wait that already reports device loss needs no recovery wait.
    assert(gpu.recoveries == recoveries);
    pthread_mutex_destroy(&direct.retireLock);
    pthread_mutex_destroy(&direct.renderPoolLock);
    pthread_mutex_destroy(&direct.submitLock);
    pthread_mutex_destroy(&direct.recordLock);

    rn_vk recovered;
    device_loss_vk(&recovered);
    device_loss_once(&recovered, 0, &recoveries);
    // A timeout escalates to exactly one recovery wait, which then reports the loss.
    assert(gpu.recoveries == recoveries + 1);
    pthread_mutex_destroy(&recovered.retireLock);
    pthread_mutex_destroy(&recovered.renderPoolLock);
    pthread_mutex_destroy(&recovered.submitLock);
    pthread_mutex_destroy(&recovered.recordLock);
    gpu.recovery_result = VK_SUCCESS;
}

static void copy_from_buffer(VkCommandBuffer cb, VkBuffer buffer, VkImage image, VkImageLayout layout,
                             uint32_t count, const VkBufferImageCopy *copies) {
    assert(cb && image && buffer && layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && count == 1);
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
        .format = RN_VK_BGRA8, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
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

static const void *retain_surface_test_owner(const void *owner) {
    ++*(unsigned *)owner;
    return owner;
}

static void release_surface_test_owner(const void *owner) {
    assert(*(const unsigned *)owner);
    --*(unsigned *)owner;
}

static void test_cached_surface_owner(rn_vk *vk) {
    unsigned references = 0;
    const size_t surfaceBytes = 4096;
    rn_vk_image *image = cached_surface(0, 16, 96);
    const size_t imageBytes = image->allocationBytes;
    rn_vk_image_bind_surface_owner(image, &references, surfaceBytes,
                                   retain_surface_test_owner, release_surface_test_owner);
    assert(references == 1);
    rn_vk_image_destroy(vk, image);
    assert(references == 0 && vk->imageCacheBytes == imageBytes);

    image = rn_vk_image_create_surface_plane(vk, RN_VK_BGRA8, 3, 6, 17, 0, 16);
    assert(image && !image->surfaceOwner && !vk->imageCacheBytes);
    rn_vk_image_bind_surface_owner(image, &references, surfaceBytes,
                                   retain_surface_test_owner, release_surface_test_owner);
    rn_vk_image_set_gpu_seed(image, 7);
    rn_vk_image_destroy(vk, image);
    assert(references == 1 && vk->imageCacheBytes == imageBytes + surfaceBytes);
    assert(!image_recyclable_candidate(image));

    image = rn_vk_image_create_surface_plane(vk, RN_VK_BGRA8, 3, 6, 17, 0, 16);
    assert(image && !vk->imageCacheBytes);
    rn_vk_image_bind_surface_owner(image, &references, surfaceBytes,
                                   retain_surface_test_owner, release_surface_test_owner);
    assert(references == 1);
    image->sharedVram[0] = calloc(1, sizeof(*image->sharedVram[0]));
    assert(image->sharedVram[0]);
    image->sharedVram[0]->externalHost = 1;
    rn_vk_image_clear_gpu_seed(image);
    rn_vk_image_destroy(vk, image);
    assert(references == 1 && vk->imageCacheBytes == imageBytes + surfaceBytes);
    assert(image_cache_purge(vk));
    assert(references == 0 && !vk->imageCacheBytes);

    image = cached_surface(0, 16, 96);
    rn_vk_image_bind_surface_owner(image, &references, image_cache_limit(vk, 0),
                                   retain_surface_test_owner, release_surface_test_owner);
    rn_vk_image_set_gpu_seed(image, 7);
    rn_vk_image_destroy(vk, image);
    assert(references == 0 && !vk->imageCacheBytes);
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
    test_cached_surface_owner(vk);
}

static void test_identity_heap_slot_survives_cache_park(rn_vk *vk) {
    vk->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    rn_vk_bindless heap;
    memset(&heap, 0, sizeof(heap));
    assert(!pthread_mutex_init(&heap.lock, NULL));
    heap.ready = 1;
    heap.identityMode = 1;
    heap.imageCap = 65536;
    heap.nextImageSlot = 12;
    rn_vk_bindless *saved = vk->bindless;
    vk->bindless = &heap;

    rn_vk_image *image = cached_surface(0, 16, 96);
    image->heapSlot = 11;
    image->heapWord = 0x500d24;
    rn_vk_image_destroy(vk, image);
    assert(vk->imageCacheBytes && image->heapSlot == 11 && heap.freeImageCount == 0);

    rn_vk_image *reused = rn_vk_image_create_surface_plane(vk, RN_VK_BGRA8, 3, 6, 17, 0, 16);
    assert(reused == image && reused->heapSlot == 11);
    rn_vk_image_destroy(vk, reused);
    assert(reused->heapSlot == 11 && heap.freeImageCount == 0);

    assert(image_cache_purge(vk));
    assert(heap.freeImageCount == 1 && heap.freeImageSlots && heap.freeImageSlots[0].slot == 11);

    free(heap.freeImageSlots);
    pthread_mutex_destroy(&heap.lock);
    vk->bindless = saved;
}

static unsigned identityNullWrites;
static VkImageView identityNullView = (VkImageView)(uintptr_t)1;
static void identity_null_update(VkDevice device, uint32_t count, const VkWriteDescriptorSet *writes, uint32_t copies, const VkCopyDescriptorSet *copy) {
    (void)device; (void)copies; (void)copy;
    for (uint32_t i = 0; i < count; i++) {
        assert(writes[i].pImageInfo && writes[i].pImageInfo[0].imageView == VK_NULL_HANDLE);
        identityNullView = writes[i].pImageInfo[0].imageView;
        identityNullWrites++;
    }
}

static void test_identity_heap_null_slot_on_release(rn_vk *vk) {
    rn_vk_bindless heap;
    memset(&heap, 0, sizeof(heap));
    assert(!pthread_mutex_init(&heap.lock, NULL));
    heap.ready = 1;
    heap.identityMode = 1;
    heap.imageCap = 16;
    heap.set = (VkDescriptorSet)(uintptr_t)902;
    heap.secondPlaneSet = (VkDescriptorSet)(uintptr_t)904;
    rn_vk_bindless *savedHeap = vk->bindless;
    const VkBool32 savedNull = vk->nullDescriptor;
    PFN_vkUpdateDescriptorSets savedUpdate = vk->UpdateDescriptorSets;
    vk->bindless = &heap;
    vk->nullDescriptor = VK_TRUE;
    vk->UpdateDescriptorSets = identity_null_update;
    identityNullWrites = 0;
    identityNullView = (VkImageView)(uintptr_t)1;

    rn_vk_image image = {.img = (VkImage)(uintptr_t)21, .view = (VkImageView)(uintptr_t)121,
        .heapSlot = 4, .viewType = VK_IMAGE_VIEW_TYPE_3D};
    rn_vk_heap_unregister_image(vk, &image);
    assert(image.heapSlot == 0 && heap.freeImageCount == 1 && heap.freeImageSlots[0].slot == 4);
    assert(identityNullWrites == 3 && identityNullView == VK_NULL_HANDLE);

    free(heap.freeImageSlots);
    pthread_mutex_destroy(&heap.lock);
    vk->bindless = savedHeap;
    vk->nullDescriptor = savedNull;
    vk->UpdateDescriptorSets = savedUpdate;
}

static VkImageView identityDummyView;
static unsigned identityDummyWrites;
static void identity_dummy_update(VkDevice device, uint32_t count, const VkWriteDescriptorSet *writes, uint32_t copies, const VkCopyDescriptorSet *copy) {
    (void)device; (void)copies; (void)copy;
    for (uint32_t i = 0; i < count; i++) {
        assert(writes[i].pImageInfo && writes[i].pImageInfo[0].imageView == identityDummyView);
        identityDummyWrites++;
    }
}

static void test_identity_heap_dummy_slot_on_release(rn_vk *vk) {
    rn_vk_bindless heap;
    memset(&heap, 0, sizeof(heap));
    assert(!pthread_mutex_init(&heap.lock, NULL));
    heap.ready = 1;
    heap.identityMode = 1;
    heap.imageCap = 16;
    heap.set = (VkDescriptorSet)(uintptr_t)902;
    heap.secondPlaneSet = (VkDescriptorSet)(uintptr_t)904;
    heap.neutralImgCount = 1;
    heap.neutralImgs[0].views[0] = (VkImageView)(uintptr_t)77;
    rn_vk_bindless *savedHeap = vk->bindless;
    const VkBool32 savedNull = vk->nullDescriptor;
    PFN_vkUpdateDescriptorSets savedUpdate = vk->UpdateDescriptorSets;
    vk->bindless = &heap;
    vk->nullDescriptor = VK_FALSE;
    vk->UpdateDescriptorSets = identity_dummy_update;
    identityDummyView = heap.neutralImgs[0].views[0];
    identityDummyWrites = 0;

    rn_vk_image image = {.img = (VkImage)(uintptr_t)22, .view = (VkImageView)(uintptr_t)122,
        .heapSlot = 6, .viewType = VK_IMAGE_VIEW_TYPE_2D};
    rn_vk_heap_unregister_image(vk, &image);
    assert(image.heapSlot == 0 && heap.freeImageCount == 1 && heap.freeImageSlots[0].slot == 6);
    assert(identityDummyWrites == 3);

    free(heap.freeImageSlots);
    pthread_mutex_destroy(&heap.lock);
    vk->bindless = savedHeap;
    vk->nullDescriptor = savedNull;
    vk->UpdateDescriptorSets = savedUpdate;
}

static void identity_view_destroy_view(VkDevice dev, VkImageView view, const VkAllocationCallbacks *a) {
    (void)dev; (void)view; (void)a;
}

static void test_identity_view_keeps_heap_slot_until_gpu_done(rn_vk *vk) {
    rn_vk_bindless heap;
    memset(&heap, 0, sizeof(heap));
    assert(!pthread_mutex_init(&heap.lock, NULL));
    heap.ready = 1;
    heap.identityMode = 1;
    heap.imageCap = 16;
    heap.set = (VkDescriptorSet)(uintptr_t)902;
    heap.secondPlaneSet = (VkDescriptorSet)(uintptr_t)904;
    rn_vk_bindless *savedHeap = vk->bindless;
    const VkBool32 savedNull = vk->nullDescriptor;
    PFN_vkUpdateDescriptorSets savedUpdate = vk->UpdateDescriptorSets;
    PFN_vkDestroyImageView savedDestroyView = vk->DestroyImageView;
    vk->bindless = &heap;
    vk->nullDescriptor = VK_TRUE;
    vk->UpdateDescriptorSets = identity_null_update;
    vk->DestroyImageView = identity_view_destroy_view;
    identityNullWrites = 0;

    rn_vk_image root = {.img = (VkImage)(uintptr_t)31};
    rn_vk_image *view = calloc(1, sizeof(*view));
    assert(view);
    view->base = &root;
    view->img = root.img;
    view->view = (VkImageView)(uintptr_t)131;
    view->heapSlot = 5;
    view->viewType = VK_IMAGE_VIEW_TYPE_2D;

    const uint64_t savedSubmitted = vk->retireSubmitted;
    const uint64_t savedCompleted = vk->retireCompleted;
    pthread_mutex_lock(&vk->retireLock);
    vk->retireSubmitted = 4;
    vk->retireCompleted = 3;
    pthread_mutex_unlock(&vk->retireLock);
    rn_vk_image_destroy(vk, view);
    assert(view->heapSlot == 5 && heap.freeImageCount == 0 && identityNullWrites == 0);

    pthread_mutex_lock(&vk->retireLock);
    vk->retireCompleted = 4;
    pthread_mutex_unlock(&vk->retireLock);
    drain_retired(vk);
    assert(heap.freeImageCount == 1 && heap.freeImageSlots[0].slot == 5);
    assert(identityNullWrites == 3);

    pthread_mutex_lock(&vk->retireLock);
    vk->retireSubmitted = savedSubmitted;
    vk->retireCompleted = savedCompleted;
    pthread_mutex_unlock(&vk->retireLock);
    free(heap.freeImageSlots);
    pthread_mutex_destroy(&heap.lock);
    vk->bindless = savedHeap;
    vk->nullDescriptor = savedNull;
    vk->UpdateDescriptorSets = savedUpdate;
    vk->DestroyImageView = savedDestroyView;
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

    // Content digest: ignores row padding, catches single-bit flips anywhere in the active payload
    // (including bit 63 and odd tail bytes), and distinguishes identical payloads across shapes.
    uint8_t padded[4 * 48];
    memset(padded, 0x33, sizeof(padded));
    for (size_t y = 0; y < 4; y++)
        for (size_t x = 0; x < 39; x++)
            padded[y * 48 + x] = (uint8_t)(y * 41 + x * 7 + 5);
    const rn_surface_digest base = rn_surface_content_hash(padded, 48, 39, 4);
    // Changing padding bytes must not alter the digest.
    for (size_t y = 0; y < 4; y++)
        for (size_t x = 39; x < 48; x++)
            padded[y * 48 + x] ^= 0xff;
    assert(rn_surface_digest_equal(base, rn_surface_content_hash(padded, 48, 39, 4)));
    // Flipping any single bit in any active byte (including MSB and odd tail) must change the digest.
    const size_t probes[][2] = {{0, 0}, {0, 7}, {0, 31}, {0, 38}, {2, 15}, {3, 38}};
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        const size_t off = probes[i][0] * 48 + probes[i][1];
        padded[off] ^= 0x80;
        assert(!rn_surface_digest_equal(base, rn_surface_content_hash(padded, 48, 39, 4)));
        padded[off] ^= 0x80;
    }
    assert(rn_surface_digest_equal(base, rn_surface_content_hash(padded, 48, 39, 4)));
    // Packed 1D vs 2D shape with the same total bytes must produce distinct digests.
    uint8_t flat[64];
    for (size_t i = 0; i < sizeof(flat); i++) flat[i] = (uint8_t)(i + 1);
    assert(!rn_surface_digest_equal(
        rn_surface_content_hash(flat, 16, 16, 4),
        rn_surface_content_hash(flat, 32, 32, 2)));
    // Wide padded rows exercise the 128-byte AVX2 loop (when supported) plus 32B/8B/tail lanes.
    uint8_t wide[4 * 352];
    memset(wide, 0x5a, sizeof(wide));
    for (size_t y = 0; y < 4; y++)
        for (size_t x = 0; x < 311; x++)
            wide[y * 352 + x] = (uint8_t)(y * 53 + x * 11 + 3);
    const rn_surface_digest wideBase = rn_surface_content_hash(wide, 352, 311, 4);
    for (size_t y = 0; y < 4; y++)
        for (size_t x = 311; x < 352; x++)
            wide[y * 352 + x] ^= 0xff;
    assert(rn_surface_digest_equal(wideBase, rn_surface_content_hash(wide, 352, 311, 4)));
    const size_t wideProbes[][2] = {
        {0, 0}, {0, 3}, {0, 7}, {0, 31}, {0, 63}, {0, 95}, {0, 127}, {0, 255}, {0, 310},
        {2, 64}, {3, 191}, {3, 310}
    };
    for (size_t i = 0; i < sizeof(wideProbes) / sizeof(wideProbes[0]); i++) {
        const size_t off = wideProbes[i][0] * 352 + wideProbes[i][1];
        wide[off] ^= 0x80;
        assert(!rn_surface_digest_equal(wideBase, rn_surface_content_hash(wide, 352, 311, 4)));
        wide[off] ^= 0x80;
    }
    assert(rn_surface_digest_equal(wideBase, rn_surface_content_hash(wide, 352, 311, 4)));
    // Also exercise the scalar path directly so both paths stay verified on AVX2 hosts.
    const rn_surface_digest scalarBase = rn_surface_content_hash_scalar(wide, 352, 311, 4);
    wide[2 * 352 + 127] ^= 0x80;
    assert(!rn_surface_digest_equal(scalarBase, rn_surface_content_hash_scalar(wide, 352, 311, 4)));
    wide[2 * 352 + 127] ^= 0x80;
    assert(rn_surface_digest_equal(scalarBase, rn_surface_content_hash_scalar(wide, 352, 311, 4)));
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
    // The wrapper/cache truth table: only the triple agreement of wrapper seed,
    // cached seed and current seed may skip the pixel comparison. Every invalid
    // or divergent input is a cache miss, including a recycled IOSurfaceID whose
    // seed happens to equal the old one.
    for (unsigned wv = 0; wv <= 1; wv++)
        for (unsigned cv = 0; cv <= 1; cv++)
            for (unsigned ws = 0; ws <= 2; ws++)
                for (unsigned cs = 0; cs <= 2; cs++)
                    for (unsigned now = 0; now <= 2; now++)
                        assert(rn_surface_seed_wrapper_unchanged((int)wv, ws, (int)cv, cs, now) ==
                               (wv && cv && ws == now && cs == now));
    assert(rn_surface_requires_pixel_check(1920, 24));
    assert(rn_surface_requires_pixel_check(1876, 24));
    assert(rn_surface_requires_pixel_check(3840, 48));
    assert(rn_surface_requires_pixel_check(3840, 56));
    assert(rn_surface_requires_pixel_check(3840, 74));
    assert(rn_surface_requires_pixel_check(5120, 96));
    assert(rn_surface_requires_pixel_check(256, 1));
    assert(!rn_surface_requires_pixel_check(255, 24));
    assert(!rn_surface_requires_pixel_check(1920, 97));
    assert(!rn_surface_requires_pixel_check(1920, 0));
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
    // Fixed order A, B. Both start due, but only one large audit fits per
    // segment. A global modulo counter used to check A and never check B.
    atomic_uint a = 0, b = 0;
    for (unsigned frame = 0; frame < 3 * RN_SEED_SAMPLE; ++frame) {
        const int first = rn_seed_audit_due(&a, 1);
        assert(first == (frame % RN_SEED_SAMPLE == 0));
        assert(rn_seed_audit_due(&b, !first) == (frame % RN_SEED_SAMPLE == 1));
    }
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
    unsigned bufs, destroyedBufs, mems, freedMems, maps, imgs, views, submits, barriers, copies;
    VkDeviceSize lastAllocSize, reqSize, reqAlign, lastCopyOffset;
    uint32_t lastAllocType, lastCopyRowLength;
    int allocFail, createBufFail, bindBufFail, mapFail;
    uint8_t dummyMap[RN_VK_BUF_SLAB_BYTES];
} slabMock;

static VkResult slab_create_buf(VkDevice dev, const VkBufferCreateInfo *info, const VkAllocationCallbacks *a, VkBuffer *out) {
    (void)dev; (void)a; (void)info;
    if (slabMock.createBufFail) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *out = (VkBuffer)(uintptr_t)++slabMock.bufs;
    return VK_SUCCESS;
}
static void slab_destroy_buf(VkDevice dev, VkBuffer buf, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    if (buf) slabMock.destroyedBufs++;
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
    if (slabMock.bindBufFail) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return VK_SUCCESS;
}
static VkResult slab_bind_img(VkDevice dev, VkImage i, VkDeviceMemory m, VkDeviceSize off) {
    (void)dev; (void)i; (void)m; (void)off;
    return VK_SUCCESS;
}
static VkResult slab_map_mem(VkDevice dev, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void **p) {
    (void)dev; (void)m; (void)o; (void)s; (void)f;
    if (slabMock.mapFail) return VK_ERROR_OUT_OF_HOST_MEMORY;
    slabMock.maps++;
    *p = slabMock.dummyMap;
    return VK_SUCCESS;
}
static VkResult slab_create_view(VkDevice dev, const VkImageViewCreateInfo *i, const VkAllocationCallbacks *a, VkImageView *out) {
    (void)dev; (void)i; (void)a;
    *out = (VkImageView)(uintptr_t)++slabMock.views;
    return VK_SUCCESS;
}
// ---- Heap agreement mocks (ADA-028): the mock driver reports per-image memory
// requirements that vary with what was created, so a query that estimated instead
// of asking the driver would diverge from what placement consumes.
static struct {
    VkDeviceSize size, alignment;
    unsigned created, destroyed, fmtProps, imgFmtProps;
    int failCreate;
} heapImgMock;

static VkResult heap_create_img(VkDevice dev, const VkImageCreateInfo *info, const VkAllocationCallbacks *a, VkImage *out) {
    (void)dev; (void)a; (void)info;
    if (heapImgMock.failCreate) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    *out = (VkImage)(uintptr_t)(0x1000 + ++heapImgMock.created);
    return VK_SUCCESS;
}
static void heap_destroy_img(VkDevice dev, VkImage img, const VkAllocationCallbacks *a) {
    (void)dev; (void)img; (void)a;
    heapImgMock.destroyed++;
}
static void heap_destroy_view(VkDevice dev, VkImageView view, const VkAllocationCallbacks *a) {
    (void)dev; (void)view; (void)a;
}
static void heap_img_reqs(VkDevice dev, VkImage img, VkMemoryRequirements *req) {
    (void)dev; (void)img;
    req->size = heapImgMock.size;
    req->alignment = heapImgMock.alignment;
    req->memoryTypeBits = 0x5; // type 0 (device_local), type 2
}
static void heap_fmt_props(VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties *p) {
    (void)pd; (void)fmt;
    heapImgMock.fmtProps++;
    p->linearTilingFeatures = 0;
    p->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
    p->bufferFeatures = 0;
}
static VkResult heap_img_fmt_props(VkPhysicalDevice pd, VkFormat fmt, VkImageType type, VkImageTiling tiling,
                                   VkImageUsageFlags usage, VkImageCreateFlags flags, VkImageFormatProperties *p) {
    (void)pd; (void)fmt; (void)type; (void)tiling; (void)usage; (void)flags;
    heapImgMock.imgFmtProps++;
    p->maxExtent = (VkExtent3D){16384, 16384, 8192};
    p->maxMipLevels = 15;
    p->maxArrayLayers = 8192;
    p->sampleCounts = 0xf;
    p->maxResourceSize = ~(size_t)0;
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
    assert(!pthread_mutex_init(&svk->recordLock, NULL));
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

static void destroy_slab_mock_locks(rn_vk *vk) {
    pthread_mutex_destroy(&vk->retireLock);
    pthread_mutex_destroy(&vk->slabLock);
    pthread_mutex_destroy(&vk->renderPoolLock);
    pthread_mutex_destroy(&vk->submitLock);
    pthread_mutex_destroy(&vk->recordLock);
}

static VkBufferImageCopy surfaceCopies[4];
static uint32_t surfaceCopyCount;
static void capture_surface_copies(VkCommandBuffer cb, VkBuffer src, VkImage dst, VkImageLayout layout,
                                   uint32_t count, const VkBufferImageCopy *copies) {
    assert(cb && src && dst && layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    assert(count && count <= sizeof(surfaceCopies) / sizeof(*surfaceCopies));
    surfaceCopyCount = count;
    memcpy(surfaceCopies, copies, count * sizeof(*copies));
}

static void test_sparse_surface_upload(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.CmdCopyBufferToImage = capture_surface_copies;
    rn_vk_buffer stage = {.buf = (VkBuffer)(uintptr_t)1, .size = 64 * 32 * 4};
    rn_vk_image im = {.w = 64, .h = 32, .d = 1, .layers = 1, .levels = 1, .texel = 4, .format = RN_VK_BGRA8,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .img = (VkImage)(uintptr_t)2, .stage = &stage, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .layout = VK_IMAGE_LAYOUT_GENERAL, .surfId = 17, .initialized = 1, .mirrorValid = 1};
    rn_vk_image *one[] = {&im};
    rn_vk_surface_host_wrote_rows(&im, 1, 2); // external writer
    rn_vk_surface_host_wrote_rect(&im, 4, 5, 4, 3);
    rn_vk_surface_host_wrote_rect(&im, 8, 5, 4, 3);
    rn_vk_surface_host_wrote_rect(&im, 6, 6, 4, 1);
    rn_vk_surface_host_wrote_rect(&im, 60, 29, 4, 3);
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch && batch_images_in(batch, one, 1) && !im.dirty && surfaceCopyCount == 3);
    unsigned char covered[32][64] = {0};
    for (unsigned i = 0; i < surfaceCopyCount; i++) {
        const VkBufferImageCopy *r = &surfaceCopies[i];
        const unsigned x = r->imageOffset.x, y = r->imageOffset.y;
        assert(r->bufferRowLength == 64 && r->bufferOffset == (y * 64 + x) * 4);
        assert(x + r->imageExtent.width <= 64 && y + r->imageExtent.height <= 32);
        for (unsigned j = y; j < y + r->imageExtent.height; j++)
            for (unsigned k = x; k < x + r->imageExtent.width; k++) covered[j][k]++;
    }
    for (unsigned y = 0; y < 32; y++) for (unsigned x = 0; x < 64; x++)
        assert(covered[y][x] == (y == 1 || (x >= 4 && x < 12 && y >= 5 && y < 8) || (x >= 60 && y >= 29)));
    VkBufferImageCopy expected[3];
    memcpy(expected, surfaceCopies, sizeof(expected));
    rn_vk_render_batch_abort(batch);
    assert(im.dirty && im.layout == VK_IMAGE_LAYOUT_GENERAL);
    surfaceCopyCount = 0;
    batch = rn_vk_render_batch_begin(&vk);
    assert(batch && batch_images_in(batch, one, 1) && surfaceCopyCount == 3);
    assert(!memcmp(expected, surfaceCopies, sizeof(expected)));
    batch->opCount++;
    vk.QueueSubmit = submit;
    gpu.reject = 1;
    assert(rn_vk_render_batch_finish(batch) == 2);
    gpu.reject = 0;
    assert(im.dirty && im.initialized && im.layout == VK_IMAGE_LAYOUT_GENERAL);
    surfaceCopyCount = 0;
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 3 && !memcmp(expected, surfaceCopies, sizeof(expected)));

    // An intervening write can reuse the list after encoding. Neither write
    // may be dropped when the original batch is abandoned.
    rn_vk_surface_host_wrote_rect(&im, 1, 1, 4, 4);
    batch = rn_vk_render_batch_begin(&vk);
    assert(batch && batch_images_in(batch, one, 1));
    rn_vk_surface_host_wrote_rect(&im, 50, 26, 2, 2);
    rn_vk_render_batch_abort(batch);
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 1 && surfaceCopies[0].imageExtent.width == 64 && surfaceCopies[0].imageExtent.height == 32);

    rn_vk_surface_host_wrote_rows(&im, 0, 1);
    rn_vk_surface_host_wrote_rows(&im, 31, 32);
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 2 && !surfaceCopies[0].imageOffset.y && surfaceCopies[1].imageOffset.y == 31);
    rn_vk_surface_host_wrote_rect(&im, 5, 5, 2, 2);
    im.mirrorValid = 0;
    rn_vk_surface_host_wrote_rect(&im, 16, 9, 3, 3);
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 1 && surfaceCopies[0].imageExtent.width == 64 && surfaceCopies[0].imageExtent.height == 32);
    im.mirrorValid = 1;

    // Packed R8 needs a four-byte aligned start without truncating the right edge.
    im.format = RN_VK_R8;
    im.texel = 1;
    rn_vk_surface_host_wrote_rect(&im, 7, 3, 4, 2);
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 1 && surfaceCopies[0].bufferOffset == 196 &&
           surfaceCopies[0].imageOffset.x == 4 && surfaceCopies[0].imageExtent.width == 7);
    rn_vk_surface_host_wrote_rect(&im, 2, 3, 60, 4);
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 1 && surfaceCopies[0].imageExtent.width == 64);
    im.w = 63;
    rn_vk_surface_host_wrote_rect(&im, 61, 7, 2, 2);
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 1 && surfaceCopies[0].bufferOffset == 4 * 63 &&
           surfaceCopies[0].imageOffset.y == 4 && surfaceCopies[0].imageExtent.height == 5);
    im.w = 64;
    im.format = RN_VK_BGRA8;
    im.texel = 4;
    for (unsigned i = 0; i <= RN_VK_MAX_DIRTY_RECTS; i++)
        rn_vk_surface_host_wrote_rect(&im, 2 * (i % 32), 2 * (i / 32), 1, 1);
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1));
    assert(surfaceCopyCount == 1 && surfaceCopies[0].imageExtent.width == 64 && surfaceCopies[0].imageExtent.height == 32);
    free(im.dirtyRects);
    destroy_slab_mock_locks(&vk);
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

    // Oversized buffers (> RN_VK_BUF_SLAB_MAX) bypass the slab pool and park in bigBufCache until purged.
    slabMock.reqSize = RN_VK_BUF_SLAB_MAX + 4096;
    rn_vk_buffer *big = rn_vk_buffer_create(&svk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(big && !big->slab && slabMock.mems == 2 && slabMock.lastAllocType == 1);
    rn_vk_buffer_destroy(&svk, big);
    assert(svk.bigBufCacheCount == 1 && slabMock.freedMems == 0);
    assert(big_buf_cache_purge(&svk) == 1 && svk.bigBufCacheCount == 0 && slabMock.freedMems == 1);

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

    // Device-local images <= RN_VK_IMG_SLAB_MAX sub-allocate from tiered type 0 VRAM slabs
    // (4 MiB / 16 MiB / 64 MiB) so small persistent textures never pin 64 MiB slabs.
    slabMock.reqSize = 256 * 1024;
    slabMock.reqAlign = 4096;
    rn_vk_image im0 = {.img = (VkImage)(uintptr_t)1, .fmt = VK_FORMAT_B8G8R8A8_UNORM, .viewType = VK_IMAGE_VIEW_TYPE_2D, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .levels = 1, .layers = 1};
    rn_vk_image im1 = {.img = (VkImage)(uintptr_t)2, .fmt = VK_FORMAT_B8G8R8A8_UNORM, .viewType = VK_IMAGE_VIEW_TYPE_2D, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .levels = 1, .layers = 1};
    VkMemoryRequirements mr0 = {.size = 256 * 1024, .alignment = 4096, .memoryTypeBits = 0x5};
    assert(prepare_image_storage(&svk, &im0, mr0, NULL, 0));
    assert(prepare_image_storage(&svk, &im1, mr0, NULL, 0));
    assert(slabMock.mems == 4 && slabMock.lastAllocType == 0 && slabMock.lastAllocSize == RN_VK_IMG_SLAB_SMALL_BYTES);
    assert(im0.slab == im1.slab && im0.slabRegion.offset == 0 && im1.slabRegion.offset == 256 * 1024);

    // Medium (2 MiB) and large (8 MiB) images land in distinct 16 MiB and 64 MiB tiers.
    VkMemoryRequirements mrMed = {.size = 2u << 20, .alignment = 4096, .memoryTypeBits = 0x5};
    VkMemoryRequirements mrBig = {.size = 8u << 20, .alignment = 4096, .memoryTypeBits = 0x5};
    rn_vk_slab *sMed = NULL, *sBig = NULL, *sSmall2 = NULL;
    rn_heap_region rMed = {0}, rBig = {0}, rSmall2 = {0};
    assert(slab_alloc(&svk, mrMed, 0, 1, &sMed, &rMed));
    assert(sMed->size == RN_VK_IMG_SLAB_MED_BYTES && slabMock.lastAllocSize == RN_VK_IMG_SLAB_MED_BYTES);
    assert(slab_alloc(&svk, mrBig, 0, 1, &sBig, &rBig));
    assert(sBig->size == RN_VK_IMG_SLAB_BYTES && slabMock.lastAllocSize == RN_VK_IMG_SLAB_BYTES);
    // Another small image must pack into the existing 4 MiB slab, not the 64 MiB slab.
    assert(slab_alloc(&svk, mr0, 0, 1, &sSmall2, &rSmall2));
    assert(sSmall2 == im0.slab && sSmall2->size == RN_VK_IMG_SLAB_SMALL_BYTES);

    slab_free(&svk, sSmall2, &rSmall2);
    slab_free(&svk, sBig, &rBig);
    slab_free(&svk, sMed, &rMed);
    slab_free(&svk, im0.slab, &im0.slabRegion);
    slab_free(&svk, im1.slab, &im1.slabRegion);
    assert(image_cache_purge(&svk) == 1 && slabMock.freedMems == slabMock.mems);

    // A normal sweep between bursts must not force another 64 MiB allocation.
    const unsigned before = slabMock.mems;
    rn_vk_slab *slab;
    rn_heap_region region;
    for (unsigned i = 0; i < 8; i++) {
        assert(slab_alloc(&svk, mr0, 0, 1, &slab, &region));
        slab_free(&svk, slab, &region);
        rn_vk_reclaim_idle(&svk, rn_profile_now() + RN_VK_IDLE_RECLAIM_PERIOD_NS,
                           RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0);
    }
    fprintf(stderr, "image slab allocations for 8 bursts separated by routine sweeps: %u\n", slabMock.mems - before);
    assert(slabMock.mems == before + 1 && svk.slabs);
    assert(rn_vk_reclaim_idle(&svk, rn_profile_now() + RN_VK_IDLE_IMAGE_TTL_NS,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0));
    assert(!svk.slabs);

    assert(slab_alloc(&svk, mr0, 0, 1, &slab, &region));
    rn_vk_reclaim_idle(&svk, rn_profile_now(), RN_VK_PRESSURE_WARN_IMAGE_TTL_NS,
                       RN_VK_PRESSURE_WARN_HOST_TTL_NS, RN_VK_PRESSURE_WARN_STAGE_TTL_NS, 1);
    assert(svk.slabs == slab && slab->refs == 1);
    slab_free(&svk, slab, &region);
    assert(rn_vk_reclaim_idle(&svk, rn_profile_now(), RN_VK_PRESSURE_WARN_IMAGE_TTL_NS,
                              RN_VK_PRESSURE_WARN_HOST_TTL_NS, RN_VK_PRESSURE_WARN_STAGE_TTL_NS, 1));
    assert(!svk.slabs && slabMock.freedMems == slabMock.mems);

    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static int hostPtrPropsFail;
static VkResult mock_host_ptr_props(VkDevice dev, VkExternalMemoryHandleTypeFlagBits type, const void *ptr, VkMemoryHostPointerPropertiesEXT *props) {
    (void)dev; (void)type; (void)ptr;
    if (hostPtrPropsFail) return VK_ERROR_FEATURE_NOT_PRESENT;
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
    rn_vk_batch_timing dmaTiming = {.waits = 3};
    assert(rn_vk_surfaces_copy_from_host_timed(&svk, &badOffset, 1, &dmaTiming) == -1);
    assert(dmaTiming.waits == 3 && !dmaTiming.fence_ns && !dmaTiming.submit_ns);
    assert(rn_vk_surfaces_copy_from_host_timed(&svk, copies, 2, &dmaTiming) == 1);
    assert(dmaTiming.waits == 4);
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
    pthread_mutex_destroy(&svk.recordLock);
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

    // ABI v4 scales Metal pixel coordinates in SPIR-V, before OpImageSample.
    const rn_vk_sampler_desc pixel = {.pixel_coords = 1, .min_filter = 1, .mag_filter = 1, .address = {1, 1, 1}};
    assert(sampler_info(&mockSamplerVk, &pixel, &red).unnormalizedCoordinates);
    mockSamplerVk.identityDomainEnabled = 1;
    assert(!sampler_info(&mockSamplerVk, &pixel, &red).unnormalizedCoordinates);
    assert(sampler_info_ex(&mockSamplerVk, &pixel, &red, 1).borderColor == VK_BORDER_COLOR_INT_TRANSPARENT_BLACK);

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
    // A repeated miss before parking the siblings must not hide a new entry.
    rn_vk_invalidate_cached_surface(&svk, 17, 0);
    rn_vk_invalidate_cached_surface(&svk, 17, 0);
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
    // A missing plane and a different ID in the same miss slot cannot
    // suppress the next invalidation of a real cached plane.
    rn_vk_invalidate_cached_surface(&svk, 17, 2);
    rn_vk_invalidate_cached_surface(&svk, 17, 1);
    assert(!otherPlane->surfSeedValid);
    rn_vk_invalidate_cached_surface(&svk, 99 ^ 0x101u, 0);
    assert(otherId->surfSeedValid);
    rn_vk_invalidate_cached_surface(&svk, 99, 0);
    assert(!otherId->surfSeedValid);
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
    pthread_mutex_destroy(&svk.recordLock);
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

    // Create an uncacheable buffer (> RN_BIG_BUF_CACHE_MAX_BYTES) and a non-cached image so destroying them calls vkFreeMemory directly.
    slabMock.reqSize = RN_BIG_BUF_CACHE_MAX_BYTES + 4096;
    slabMock.reqAlign = 256;
    rn_vk_buffer *buf = rn_vk_buffer_create(vk, RN_BIG_BUF_CACHE_MAX_BYTES + 4096);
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
    rn_vk_buffer *syncBuf = rn_vk_buffer_create(vk, RN_BIG_BUF_CACHE_MAX_BYTES + 4096);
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
    assert(cb && img && dst && layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && count == 1);
    assert(copies->bufferOffset == 4096 && copies->bufferRowLength == 80);
    assert(copies->imageExtent.width == 64 && copies->imageExtent.height == 8);
    slabMock.copies++;
}

static VkDeviceAddress addressable_host_result;
static VkExternalMemoryFeatureFlags addressable_host_features;

static void addressable_host_properties(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *properties) {
    (void)pd;
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT *host = properties->pNext;
    assert(host->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT);
    host->minImportedHostPointerAlignment = 8192;
}

static void addressable_external_buffer_properties(VkPhysicalDevice pd, const VkPhysicalDeviceExternalBufferInfo *query,
    VkExternalBufferProperties *properties) {
    (void)pd;
    assert(query->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT);
    assert(query->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    properties->externalMemoryProperties.externalMemoryFeatures = addressable_host_features;
}

static VkResult addressable_create_buffer(VkDevice dev, const VkBufferCreateInfo *info, const VkAllocationCallbacks *alloc, VkBuffer *buffer) {
    const VkExternalMemoryBufferCreateInfo *external = info->pNext;
    assert(external->handleTypes == VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT);
    assert(info->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    assert(info->usage & VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT);
    return slab_create_buf(dev, info, alloc, buffer);
}

static VkResult addressable_allocate_memory(VkDevice dev, const VkMemoryAllocateInfo *info,
    const VkAllocationCallbacks *alloc, VkDeviceMemory *memory) {
    const VkMemoryAllocateFlagsInfo *flags = info->pNext;
    assert(flags->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO && (flags->flags & VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT));
    const VkImportMemoryHostPointerInfoEXT *import = flags->pNext;
    assert(import->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT);
    assert(import->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT && import->pHostPointer == (void *)0x200000);
    return slab_alloc_mem(dev, info, alloc, memory);
}

static VkDeviceAddress addressable_get_buffer_address(VkDevice dev, const VkBufferDeviceAddressInfo *info) {
    (void)dev;
    assert(info->buffer);
    return addressable_host_result;
}

static void test_fragment_color_location_remap(void) {
    // Select the output variable and the output block member, while leaving an
    // input with the same location and its descriptor decorations unchanged.
    uint32_t words[] = {
        0x07230203u, 0x00010000u, 0, 9, 0,
        (4u << 16) | 71, 6, 30, 0,
        (4u << 16) | 71, 7, 30, 0,
        (5u << 16) | 72, 2, 0, 30, 1,
        (4u << 16) | 71, 6, 33, 0,
        (4u << 16) | 32, 3, 1, 1,
        (4u << 16) | 32, 4, 3, 1,
        (4u << 16) | 32, 5, 3, 2,
        (4u << 16) | 59, 3, 6, 1,
        (4u << 16) | 59, 4, 7, 3,
        (4u << 16) | 59, 5, 8, 3,
    };
    const unsigned physical[8] = {2, 4, 0, 3, 1, 5, 6, 7};
    const size_t count = sizeof(words) / sizeof(*words);
    assert(remap_fragment_locations(words, count, physical));
    assert(words[8] == 0 && words[12] == 2 && words[17] == 4 && words[21] == 0);
    assert(!remap_fragment_locations(words, count - 1, physical));
}

static void test_addressable_host_import(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    slabMock.reqSize = slabMock.reqAlign = 8192;
    vk.bufferDeviceAddress = 1;
    vk.GetBufferDeviceAddress = addressable_get_buffer_address;
    vk.GetPhysicalDeviceProperties2 = addressable_host_properties;
    vk.GetPhysicalDeviceExternalBufferProperties = addressable_external_buffer_properties;
    vk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    vk.CreateBuffer = addressable_create_buffer;
    vk.AllocateMemory = addressable_allocate_memory;
    void *memory = (void *)0x200000;
    addressable_host_features = VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT | VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
    assert(!rn_vk_import_host_buffer_rw_addressable(&vk, memory, 8192));
    addressable_host_features = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
    assert(!rn_vk_import_host_buffer_rw_addressable(&vk, (void *)0x201000, 8192));
    assert(!slabMock.bufs && !slabMock.mems);
    addressable_host_result = 0;
    assert(!rn_vk_import_host_buffer_rw_addressable(&vk, memory, 8192) && slabMock.freedMems == 1);
    addressable_host_result = 0x300000;
    rn_vk_buffer *buffer = rn_vk_import_host_buffer_rw_addressable(&vk, memory, 8192);
    assert(buffer && rn_vk_buffer_address(buffer) == addressable_host_result);
    assert(rn_vk_buffer_contents(buffer) == memory && rn_vk_buffer_length(buffer) == 8192 && buffer->externalHost);
    rn_vk_buffer_destroy(&vk, buffer);
    assert(slabMock.freedMems == 2);

    // With no addressable import the v4 caller must use its mapped shadow.
    // The legacy path may still import the same pages without a device address.
    vk.CreateBuffer = slab_create_buf;
    vk.AllocateMemory = slab_alloc_mem;
    vk.GetPhysicalDeviceExternalBufferProperties = NULL;
    buffer = rn_vk_import_host_buffer_rw_best(&vk, memory, 8192, 1);
    assert(buffer && !rn_vk_buffer_address(buffer));
    rn_vk_buffer_destroy(&vk, buffer);
    vk.identityDomainEnabled = 1;
    assert(!rn_vk_import_host_buffer_rw_best(&vk, memory, 8192, 1));
}

static void test_host_writeback(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.CmdCopyImageToBuffer = writeback_img_to_buf;
    vk.hostimport = 1;
    assert(!rn_vk_supports_host_buffer_import(&vk));
    vk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    assert(rn_vk_supports_host_buffer_import(&vk));
    vk.hostimport = 0;
    assert(!rn_vk_supports_host_buffer_import(&vk));
    vk.hostimport = 1;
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
    pthread_mutex_destroy(&vk.recordLock);
}

static void test_heap_agreement(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.CreateImage = heap_create_img;
    svk.DestroyImage = heap_destroy_img;
    svk.DestroyImageView = heap_destroy_view;
    svk.GetImageMemoryRequirements = heap_img_reqs;
    svk.GetPhysicalDeviceFormatProperties = heap_fmt_props;
    svk.GetPhysicalDeviceImageFormatProperties = heap_img_fmt_props;
    svk.heapGranularity = 4096;
    svk.sampleCounts = 0xf;
    svk.textureCompressionBC = 1;

    struct { int format; uint32_t w, h, d, samples, levels, layers; rn_vk_image_type type; const char *name; } cases[] = {
        {RN_VK_RGBA8, 256, 256, 1, 1, 1, 1, RN_IMAGE_2D, "rgba8-2d"},
        {RN_VK_RGBA8, 1920, 1080, 1, 1, 11, 1, RN_IMAGE_2D, "rgba8-mipchain"},
        {RN_VK_RGBA8, 512, 512, 1, 4, 1, 1, RN_IMAGE_2D, "rgba8-msaa4"},
        {RN_VK_BC1_RGBA, 256, 256, 1, 1, 1, 1, RN_IMAGE_2D, "bc1-block-compressed"},
        {RN_VK_BC1_RGBA, 1024, 1024, 1, 1, 11, 1, RN_IMAGE_2D, "bc1-mipchain"},
        {RN_VK_RGBA8, 64, 64, 1, 1, 1, 6, RN_IMAGE_CUBE, "cube"},
        {RN_VK_R8, 128, 128, 1, 1, 1, 1, RN_IMAGE_2D, "r8"},
    };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        // A driver whose requirements do not follow any simple formula of the
        // request: size and alignment both prime-ish, different per case.
        heapImgMock.size = 1037 * (c + 3) * 4096 + 123;
        heapImgMock.alignment = (c % 3 == 0) ? 8192 : (c % 3 == 1) ? 4096 : 65536;
        rn_vk_size_alignment q = rn_vk_heap_image_requirements(&svk, cases[c].format, cases[c].w, cases[c].h, cases[c].d,
            cases[c].samples, cases[c].levels, cases[c].layers, cases[c].type);
        assert(q.size && q.alignment);
        // The query rounds the driver size up to heap granularity and never reports
        // an alignment below it; the raw driver answer would not coincide.
        assert(q.size == ((heapImgMock.size + 4095) & ~(VkDeviceSize)4095));
        assert(q.alignment == (heapImgMock.alignment > 4096 ? heapImgMock.alignment : 4096));
        // Placement consumes exactly the reported size and honours the alignment.
        const uint64_t heapBytes = q.size * 2 + q.alignment;
        rn_vk_heap *heap = rn_vk_heap_create(&svk, heapBytes, 1);
        assert(heap);
        rn_vk_image *im = rn_vk_heap_image_create(&svk, heap, UINT64_MAX, cases[c].format, cases[c].w, cases[c].h, cases[c].d,
            cases[c].samples, cases[c].levels, cases[c].layers, cases[c].type);
        assert(im);
        assert(heap->used == q.size);
        assert(im->region.span == q.size);
        assert(im->region.offset % q.alignment == 0);
        // A second image lands after the first, aligned, without overlap.
        rn_vk_image *im2 = rn_vk_heap_image_create(&svk, heap, UINT64_MAX, cases[c].format, cases[c].w, cases[c].h, cases[c].d,
            cases[c].samples, cases[c].levels, cases[c].layers, cases[c].type);
        if (im2) {
            assert(im2->region.offset >= im->region.offset + im->region.span);
            assert(im2->region.offset % q.alignment == 0);
        }
        // An explicitly misaligned offset is rejected; an aligned overlapping one too.
        assert(!rn_vk_heap_image_create(&svk, heap, q.alignment / 2 ? q.alignment / 2 : 1, cases[c].format, cases[c].w, cases[c].h, cases[c].d,
                cases[c].samples, cases[c].levels, cases[c].layers, cases[c].type) || q.alignment / 2 == 0);
        rn_vk_image_destroy(&svk, im);
        if (im2) rn_vk_image_destroy(&svk, im2);
        rn_vk_heap_destroy(&svk, heap);
    }

    // Overflow: a heap exactly one image large refuses the second image cleanly.
    heapImgMock.size = 4096 * 10;
    heapImgMock.alignment = 4096;
    rn_vk_size_alignment q = rn_vk_heap_image_requirements(&svk, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D);
    rn_vk_heap *tight = rn_vk_heap_create(&svk, q.size, 1);
    assert(tight);
    rn_vk_image *a = rn_vk_heap_image_create(&svk, tight, UINT64_MAX, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D);
    assert(a);
    rn_vk_image *b = rn_vk_heap_image_create(&svk, tight, UINT64_MAX, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D);
    assert(!b);
    rn_vk_image_destroy(&svk, a);
    rn_vk_heap_destroy(&svk, tight);

    // Texture allocation failure: both the requirements query and placed-image
    // creation fail closed, consume no heap and destroy any partially created object.
    heapImgMock.failCreate = 1;
    rn_vk_size_alignment failedQuery = rn_vk_heap_image_requirements(&svk, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D);
    assert(!failedQuery.size && !failedQuery.alignment);
    rn_vk_heap *failureHeap = rn_vk_heap_create(&svk, q.size, 1);
    assert(failureHeap);
    assert(!rn_vk_heap_image_create(&svk, failureHeap, UINT64_MAX, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D));
    assert(failureHeap->used == 0);
    heapImgMock.failCreate = 0;
    rn_vk_image *placed = rn_vk_heap_image_create(&svk, failureHeap, UINT64_MAX, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D);
    assert(placed && failureHeap->used == q.size);
    rn_vk_image_destroy(&svk, placed);
    assert(failureHeap->used == 0);
    rn_vk_heap_destroy(&svk, failureHeap);
    // The query path created and destroyed one Vulkan image per query without
    // leaking or binding anything.
    assert(heapImgMock.created == heapImgMock.destroyed);
    printf("heap size/alignment agreement across block formats, mips, MSAA, overflow: PASS\n");
}

static void test_cache_budget(void) {
    // ADA-015 removal gate: cache budgets derive from the device-local heap the
    // driver reports, uniformly — no executable-name keying anywhere in the
    // computation. Hand-built instances (zero heaps) sit at the floor.
    VkPhysicalDeviceMemoryProperties mp;
    memset(&mp, 0, sizeof(mp));
    assert(rn_vk_cache_budget(&mp, 0, 0) == RN_VK_IMAGE_CACHE_BYTES);
    assert(rn_vk_cache_budget(&mp, 0, 1) == RN_VK_IMAGE_CACHE_STAGE_BYTES);
    // An 8 GB card (the RX 7600: two device-local heaps in RADV, VRAM + GTT) lands
    // at heap/RN_VK_CACHE_HEAP_FRACTION with the stage half of it, above the floor and under the ceiling.
    mp.memoryHeapCount = 3;
    mp.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    mp.memoryHeaps[0].size = UINT64_C(6) << 30;
    mp.memoryHeaps[1].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    mp.memoryHeaps[1].size = UINT64_C(2) << 30;
    mp.memoryHeaps[2].flags = 0; // host heap: not counted
    mp.memoryHeaps[2].size = UINT64_C(16) << 30;
    const size_t expect = (size_t)((UINT64_C(8) << 30) / RN_VK_CACHE_HEAP_FRACTION);
    assert(rn_vk_cache_budget(&mp, 0, 0) == expect);
    assert(rn_vk_cache_budget(&mp, 0, 1) == expect / 2);
    // Large cards are capped; small cards are floored; explicit overrides win.
    mp.memoryHeaps[0].size = UINT64_C(64) << 30;
    mp.memoryHeaps[1].size = 0;
    assert(rn_vk_cache_budget(&mp, 0, 0) == RN_VK_CACHE_CEILING_BYTES);
    assert(rn_vk_cache_budget(&mp, 0, 1) == RN_VK_CACHE_CEILING_BYTES / 2);
    mp.memoryHeaps[0].size = UINT64_C(1) << 30;
    assert(rn_vk_cache_budget(&mp, 0, 0) == RN_VK_IMAGE_CACHE_BYTES);
    assert(rn_vk_cache_budget(&mp, 64u << 20, 0) == (64u << 20));
    assert(rn_vk_cache_budget(&mp, 17u << 20, 1) == (17u << 20));
    // A hand-built instance without device-open limits reads the floor.
    rn_vk svk;
    memset(&svk, 0, sizeof(svk));
    assert(image_cache_limit(&svk, 0) == RN_VK_IMAGE_CACHE_BYTES);
    assert(image_cache_limit(&svk, 1) == RN_VK_IMAGE_CACHE_STAGE_BYTES);
    svk.cacheBytesLimit = expect;
    svk.cacheStageLimit = expect / 2;
    assert(image_cache_limit(&svk, 0) == expect && image_cache_limit(&svk, 1) == expect / 2);
    printf("cache budget derives from device-local heap, floor/ceiling/override: PASS\n");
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

    unsetenv("RN_VK_DIRECT_TRANSFER");
    configure_vk_env();
    // A mapped device-local stage is already on the right heap, even at 4 MiB.
    staging.inVram = 1;
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk, cb, &big, 1);
    transfer_image(&svk, cb, &big, 0);
    assert(!svk.bounceTried && !svk.bounce && !bounceMock.bufferCopies);
    assert(bounceMock.bufToImg == 1 && bounceMock.imgToBuf == 1 &&
           bounceMock.imgCopySrc == staging.buf && bounceMock.imgCopyDst == staging.buf);

    // Default: a nonlocal transfer over 1 MiB uses the tiered device-local bounce buffer (8 MiB for 4 MiB).
    staging.inVram = 0;
    memset(&bounceMock, 0, sizeof(bounceMock));
    transfer_image(&svk, cb, &big, 1);
    assert(svk.bounce && svk.bounceSize == RN_VK_BOUNCE_SMALL_BYTES && bounceMock.bufferCopies == 1 && bounceMock.bufToImg == 1);
    assert(bounceMock.lastSrc == staging.buf && bounceMock.lastDst == svk.bounce);
    assert(!bounceMock.lastSrcOff && !bounceMock.lastDstOff && bounceMock.lastSize == (VkDeviceSize)(4u << 20));
    assert(bounceMock.imgCopySrc == svk.bounce);
    const unsigned bufs = slabMock.bufs;
    transfer_image(&svk, cb, &big, 1);
    assert(slabMock.bufs == bufs && bounceMock.bufferCopies == 2);

    // Idle reclaim frees bounce buffer after TTL when GPU is idle and allows re-creation.
    const unsigned freedBeforeBounce = slabMock.freedMems;
    assert(bounce_reclaim_idle(&svk, svk.bounceLastUseNs + RN_VK_IDLE_STAGE_TTL_NS + 1ull, RN_VK_IDLE_STAGE_TTL_NS) == 1);
    assert(!svk.bounce && !svk.bounceSize && !svk.bounceTried && slabMock.freedMems == freedBeforeBounce + 1);
    transfer_image(&svk, cb, &big, 1);
    assert(svk.bounce && svk.bounceSize == RN_VK_BOUNCE_SMALL_BYTES);
    // Do not destroy/grow an in-flight bounce buffer before its submission completes.
    rn_vk_buffer big12Stage = {.buf = (VkBuffer)(uintptr_t)0x5353, .size = 12u << 20};
    rn_vk_image big12 = {.w = 2048, .h = 1536, .d = 1, .layers = 1, .levels = 1, .texel = 4,
        .img = (VkImage)(uintptr_t)0x6363, .stage = &big12Stage, .initialized = 1,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D};
    transfer_image(&svk, cb, &big12, 1);
    assert(svk.bounce && svk.bounceSize == RN_VK_BOUNCE_SMALL_BYTES);
    // Once the GPU completes that submission, the larger transfer cleanly grows to 16 MiB.
    svk.submitted = 1;
    svk.completed = 1;
    transfer_image(&svk, cb, &big12, 1);
    assert(svk.bounce && svk.bounceSize == RN_VK_BOUNCE_MED_BYTES);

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
    pthread_mutex_destroy(&svk.recordLock);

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
    pthread_mutex_destroy(&svk2.recordLock);

    unsetenv("RN_VK_DIRECT_TRANSFER");
    configure_vk_env();
}

// RN_PROFILE_PIPELINE_SECONDS stops the trace by itself: events flow until the deadline, then rn_profile_start
// returns 0 and rn_profile_end emits nothing. The events also go to stderr; they are captured in a pipe so the
// caller's own trace check sees none of them.
static void test_profile_deadline(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.readbackQueries = (VkQueryPool)(uintptr_t)1;
    vk.CmdResetQueryPool = reset_queries;
    vk.CmdWriteTimestamp = timestamp;
    vk.profileRenderBatch = 1;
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
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch && batch->gpuSample);
    rn_vk_render_batch_abort(batch);
    sleep(2);
    rn_profile_end("test", "straddled_deadline", start, 0, 0);
    assert(rn_profile_start() == 0);
    assert(rn_profile_start() == 0);   // switched off for good
    rn_profile_end("test", "after_deadline", rn_profile_start(), 0, -1);   // start is 0: nothing is emitted
    batch = rn_vk_render_batch_begin(&vk);
    assert(batch && !batch->gpuSample);
    rn_vk_render_batch_abort(batch);
    vk.forceBatchTimestamps = 1;
    batch = rn_vk_render_batch_begin(&vk);
    assert(batch && batch->gpuSample);
    rn_vk_render_batch_abort(batch);
    destroy_slab_mock_locks(&vk);
    char buf[8192];
    size_t n = 0;
    ssize_t r;
    while ((r = read(pfd[0], buf + n, sizeof(buf) - 1 - n)) > 0) n += (size_t)r;
    buf[n] = 0;
    assert(strstr(buf, "stage=test path=before_deadline"));
    assert(!strstr(buf, "straddled_deadline"));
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
    reused->allocationBytes = RN_VK_IMAGE_CACHE_BYTES + 4096;
    free(reused->stage);
    reused->stage = NULL;
    rn_vk_image_destroy(&svk, reused);
    assert(slabMock.freedMems == 1);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static struct {
    unsigned rpCount, gpCount, fbCount;
    uint32_t lastRpAttCount, lastSubpassColorCount, lastColorRef[8], lastDepthRef;
    VkBool32 lastPrimRestart;
    uint32_t lastBlendAttCount;
    VkBool32 lastBlendEnable[8];
    VkColorComponentFlags lastWriteMask[8];
    uint32_t lastStageCount;
    uint32_t lastFbAttCount;
    VkImageView lastFbViews[9];
    VkImageAspectFlags lastViewAspect;
    uint32_t lastBindingCount, lastBindingStride[8];
    unsigned bind1Calls, bind2Calls;
    uint32_t bindFirst[8], bindCount[8];
    VkBuffer boundVb[RN_VK_MAX_VERTEX_BINDINGS];
    VkDeviceSize boundOff[RN_VK_MAX_VERTEX_BINDINGS], bind2Stride[RN_VK_MAX_VERTEX_BINDINGS];
    uint32_t divisorCount, divisorBinding[4], divisorValue[4];
    uint32_t lastInputCount, lastInputRef[8], lastDependencyCount;
    VkSubpassDescriptionFlags lastSubpassFlags;
    VkPipelineColorBlendStateCreateFlags lastBlendFlags;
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
    tier1Mock.lastInputCount = info->pSubpasses[0].inputAttachmentCount;
    for (uint32_t i = 0; i < tier1Mock.lastInputCount && i < 8; i++) tier1Mock.lastInputRef[i] = info->pSubpasses[0].pInputAttachments[i].attachment;
    tier1Mock.lastDependencyCount = info->dependencyCount;
    tier1Mock.lastSubpassFlags = info->pSubpasses[0].flags;
    *o = (VkRenderPass)(uintptr_t)1;
    return VK_SUCCESS;
}
static void t1_destroy_rp(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks *a) { (void)d; (void)rp; (void)a; }
static VkResult t1_create_gp(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *a, VkPipeline *o) {
    (void)d; (void)c; (void)n; (void)a;
    tier1Mock.gpCount++;
    tier1Mock.lastPrimRestart = info->pInputAssemblyState->primitiveRestartEnable;
    tier1Mock.lastStageCount = info->stageCount;
    tier1Mock.lastBindingCount = info->pVertexInputState->vertexBindingDescriptionCount;
    for (uint32_t i = 0; i < tier1Mock.lastBindingCount && i < 8; i++)
        tier1Mock.lastBindingStride[i] = info->pVertexInputState->pVertexBindingDescriptions[i].stride;
    tier1Mock.divisorCount = 0;
    for (const VkBaseInStructure *n = info->pVertexInputState->pNext; n; n = n->pNext) {
        if (n->sType != VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT) continue;
        const VkPipelineVertexInputDivisorStateCreateInfoEXT *di = (const void *)n;
        tier1Mock.divisorCount = di->vertexBindingDivisorCount;
        for (uint32_t i = 0; i < di->vertexBindingDivisorCount && i < 4; i++) {
            tier1Mock.divisorBinding[i] = di->pVertexBindingDivisors[i].binding;
            tier1Mock.divisorValue[i] = di->pVertexBindingDivisors[i].divisor;
        }
    }
    tier1Mock.lastBlendFlags = info->pColorBlendState->flags;
    tier1Mock.lastBlendAttCount = info->pColorBlendState->attachmentCount;
    for (uint32_t i = 0; i < tier1Mock.lastBlendAttCount && i < 8; i++) {
        tier1Mock.lastBlendEnable[i] = info->pColorBlendState->pAttachments[i].blendEnable;
        tier1Mock.lastWriteMask[i] = info->pColorBlendState->pAttachments[i].colorWriteMask;
    }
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

static VkResult t1_create_qp(VkDevice d, const VkQueryPoolCreateInfo *i, const VkAllocationCallbacks *a, VkQueryPool *o) { (void)d; (void)i; (void)a; *o = (VkQueryPool)(uintptr_t)1; return VK_SUCCESS; }
static void t1_destroy_qp(VkDevice d, VkQueryPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static void t1_reset_qp(VkCommandBuffer cb, VkQueryPool p, uint32_t f, uint32_t c) { (void)cb; (void)p; (void)f; (void)c; }
static void t1_begin_q(VkCommandBuffer cb, VkQueryPool p, uint32_t q, VkQueryControlFlags f) { (void)cb; (void)p; (void)q; (void)f; }
static void t1_end_q(VkCommandBuffer cb, VkQueryPool p, uint32_t q) { (void)cb; (void)p; (void)q; }
static void t1_copy_q(VkCommandBuffer cb, VkQueryPool p, uint32_t f, uint32_t c, VkBuffer b, VkDeviceSize o, VkDeviceSize st, VkQueryResultFlags fl) {
    (void)cb; (void)p; (void)f; (void)c; (void)b; (void)o; (void)st; (void)fl;
}

static void t1_record_vb(uint32_t first, uint32_t count, const VkBuffer *b, const VkDeviceSize *o) {
    const unsigned call = tier1Mock.bind1Calls + tier1Mock.bind2Calls;
    assert(call < 8 && count && first < RN_VK_MAX_VERTEX_BINDINGS && count <= RN_VK_MAX_VERTEX_BINDINGS - first);
    tier1Mock.bindFirst[call] = first;
    tier1Mock.bindCount[call] = count;
    memcpy(tier1Mock.boundVb + first, b, count * sizeof(*b));
    memcpy(tier1Mock.boundOff + first, o, count * sizeof(*o));
}
static void t1_bind_vb(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer *b, const VkDeviceSize *o) {
    (void)cb;
    t1_record_vb(first, count, b, o);
    tier1Mock.bind1Calls++;
}
static void t1_bind_vb2(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer *b, const VkDeviceSize *o, const VkDeviceSize *sizes, const VkDeviceSize *strides) {
    (void)cb;
    assert(!sizes && strides);
    t1_record_vb(first, count, b, o);
    memcpy(tier1Mock.bind2Stride + first, strides, count * sizeof(*strides));
    tier1Mock.bind2Calls++;
}

static struct { unsigned vpCalls, scCalls, vpCount, scCount; VkViewport vps[16]; VkRect2D scs[16]; } countMock;
static void t1_vp_count(VkCommandBuffer cb, uint32_t n, const VkViewport *v) {
    (void)cb; assert(n && n <= 16);
    countMock.vpCalls++; countMock.vpCount = n; memcpy(countMock.vps, v, n * sizeof(*v));
}
static void t1_sc_count(VkCommandBuffer cb, uint32_t n, const VkRect2D *r) {
    (void)cb; assert(n && n <= 16);
    countMock.scCalls++; countMock.scCount = n; memcpy(countMock.scs, r, n * sizeof(*r));
}

// The direct buffer<->image layout of depth and stencil planes, judged against a view (its own level and slice, its own aspect), never against the root alone.
// Depth/stencil resolve modes are exact: no substitute for a mode the device lacks, NONE for a disabled or absent plane, and the independent-resolve rules for combined formats.
// Compute geometry against the stored device limits: product and per-axis layout, flattened shapes, no wrap, group counts, and rejection before any Vulkan callback.
static size_t flat_module(uint32_t *w, uint32_t yValue, int ySpec, unsigned extraSpecs) {
    size_t n = 0;
    w[n++] = 0x07230203u; w[n++] = 0x00010300u; w[n++] = 0; w[n++] = 100; w[n++] = 0;
    for (unsigned k = 0; k < extraSpecs; k++) { w[n++] = (4u << 16) | 71u; w[n++] = 1000 + k; w[n++] = 1; w[n++] = 50 + k; }   // unrelated SpecId decorations
    w[n++] = (4u << 16) | 71u; w[n++] = 9; w[n++] = 11; w[n++] = 25;                  // %9 is BuiltIn WorkgroupSize
    w[n++] = (4u << 16) | 71u; w[n++] = 10; w[n++] = 1; w[n++] = 7;                   // %10 (x) has SpecId 7
    if (ySpec) { w[n++] = (4u << 16) | 71u; w[n++] = 11; w[n++] = 1; w[n++] = 8; }
    w[n++] = (4u << 16) | 21u; w[n++] = 1; w[n++] = 32; w[n++] = 0;                   // %1 uint
    w[n++] = (4u << 16) | 50u; w[n++] = 1; w[n++] = 10; w[n++] = 8;                   // x: OpSpecConstant
    if (ySpec) { w[n++] = (4u << 16) | 50u; w[n++] = 1; w[n++] = 11; w[n++] = 1; }
    else { w[n++] = (4u << 16) | 43u; w[n++] = 1; w[n++] = 11; w[n++] = yValue; }       // y: OpConstant
    w[n++] = (4u << 16) | 43u; w[n++] = 1; w[n++] = 12; w[n++] = 1;                    // z: OpConstant 1
    w[n++] = (6u << 16) | 51u; w[n++] = 2; w[n++] = 9; w[n++] = 10; w[n++] = 11; w[n++] = 12;
    return n * 4;
}

static void test_compute_limits(void) {
    uint32_t mod[1024];
    assert(spirv_flat_workgroup_spec_id(mod, flat_module(mod, 1, 0, 0)) == 7);          // WorkgroupSize = (x, 1, 1)
    assert(spirv_flat_workgroup_spec_id(mod, flat_module(mod, 4, 0, 0)) == -1);         // a fixed Y above 1 is not flattened
    assert(spirv_flat_workgroup_spec_id(mod, flat_module(mod, 1, 1, 0)) == -1);         // Y with a SpecId is the three-axis form
    assert(spirv_flat_workgroup_spec_id(mod, flat_module(mod, 1, 0, 200)) == 7);        // no cap on unrelated spec decorations
    assert(spirv_flat_workgroup_spec_id(mod, 16) == -1);
    rn_vk vk = {0};
    assert(rn_vk_max_compute_threads(NULL) == 0 && rn_vk_max_compute_threads(&vk) == 0);   // unknown is zero, never 1024
    vk.maxComputeInvocations = 1024;
    vk.maxComputeLocalSize[0] = 1024; vk.maxComputeLocalSize[1] = 1024; vk.maxComputeLocalSize[2] = 64;
    vk.maxComputeGroupCount[0] = vk.maxComputeGroupCount[1] = vk.maxComputeGroupCount[2] = 65535;
    assert(rn_vk_max_compute_threads(&vk) == 1024);
    vk.maxComputeInvocations = 256;
    assert(rn_vk_max_compute_threads(&vk) == 256);
    vk.maxComputeInvocations = 1024;
    const uint32_t okShape[3] = {32, 32, 1}, line[3] = {1024, 1, 1}, wide[3] = {1025, 1, 1}, deep[3] = {1, 1, 65}, big[3] = {32, 32, 2}, zero[3] = {0, 1, 1}, wrap[3] = {65536, 65536, 1};
    assert(compute_local_fits(&vk, okShape, 0) && compute_local_fits(&vk, line, 0));
    assert(!compute_local_fits(&vk, wide, 0) && !compute_local_fits(&vk, deep, 0) && !compute_local_fits(&vk, big, 0) && !compute_local_fits(&vk, zero, 0) && !compute_local_fits(&vk, wrap, 0));
    const uint32_t flatShape[3] = {512, 2, 1};
    assert(compute_local_fits(&vk, flatShape, 1));
    vk.maxComputeLocalSize[0] = 512;                                     // the product of a flattened shape must fit the first axis alone
    assert(!compute_local_fits(&vk, flatShape, 1) && compute_local_fits(&vk, flatShape, 0));
    vk.maxComputeLocalSize[0] = 1024;
    rn_vk unknown = {0};
    assert(!compute_local_fits(&unknown, okShape, 0));                   // unknown limits are not unlimited
    const uint32_t fits[3] = {65535, 1, 1}, over[3] = {65536, 1, 1}, huge[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    assert(compute_groups_fit(&vk, fits) && !compute_groups_fit(&vk, over) && !compute_groups_fit(&vk, huge));
    // three 32-bit axes must not wrap in the product (2^22 * 2^21 * 2^21 is 2^64), flattened or not
    const uint32_t wrapAxes[3] = {1u << 22, 1u << 21, 1u << 21};
    assert(!compute_local_fits(&vk, wrapAxes, 1) && !compute_local_fits(&vk, wrapAxes, 0));
    // the dispatcher refuses before recording anything: this vk has no Vulkan callback, so any call would crash
    rn_vk_compute c = {.spec = 1, .flat_spec_id = -1};
    region r = {.local = {1, 1, 1}, .groups = {65536, 1, 1}};
    assert(dispatch_regions_locked(&vk, &c, NULL, NULL, NULL, &r, 1) == 5);
    r.groups[0] = UINT32_MAX;
    assert(dispatch_regions_locked(&vk, &c, NULL, NULL, NULL, &r, 1) == 5);
    r.groups[0] = 1; r.local[0] = 2048;
    assert(dispatch_regions_locked(&vk, &c, NULL, NULL, NULL, &r, 1) == 5);
    r.local[0] = 1; r.local[1] = 1; r.local[2] = 65;
    assert(dispatch_regions_locked(&vk, &c, NULL, NULL, NULL, &r, 1) == 5);
    rn_vk_compute flatC = {.spec = 1, .flat_spec_id = 0};
    assert(rn_vk_compute_local_size_fits(&vk, &c, okShape));
    assert(!rn_vk_compute_local_size_fits(&vk, &c, deep));
    assert(rn_vk_compute_local_size_fits(&vk, &flatC, deep));
    assert(!rn_vk_compute_local_size_fits(&vk, &flatC, wrapAxes));
    memcpy(r.local, wrapAxes, 12); r.groups[0] = 1;
    assert(dispatch_regions_locked(&vk, &flatC, NULL, NULL, NULL, &r, 1) == 5);
    // a dynamic dispatch checks the whole threadgroup shape and the group counts near UINT32_MAX without executing anything
    pthread_mutex_init(&vk.recordLock, NULL);
    pthread_mutex_init(&vk.submitLock, NULL);
    rn_vk_compute dyn = {.spec = 1, .dyn = 1, .flat_spec_id = -1};
    const uint32_t grid[3] = {UINT32_MAX, 1, 1}, tpt2[3] = {2, 1, 1}, tpt1[3] = {1, 1, 1}, tooBig[3] = {2048, 1, 1}, tpt10[3] = {1025, 1, 1};
    rn_vk_render_batch batch = {.vk = &vk, .slot = 1};
    assert(rn_vk_render_batch_dispatch_direct(&batch, &c, NULL, NULL, over, grid, tpt1) == 5);
    assert(rn_vk_render_batch_dispatch_direct(&batch, &dyn, NULL, NULL, fits, grid, tpt2) == 5);
    rn_vk_compute textured = {.nbind = 1, .kinds = {RN_VK_STORAGE_IMAGE}};
    assert(rn_vk_render_batch_dispatch_direct(&batch, &textured, NULL, NULL, fits, grid, tpt1) == 6);
    assert(!batch.count);
    assert(rn_vk_dispatch_threads(&vk, &dyn, NULL, grid, tpt2) == 5);    // ceil(UINT32_MAX / 2) groups: more than the device allows, no wrap
    assert(rn_vk_dispatch_threads(&vk, &dyn, NULL, grid, tpt1) == 5);
    assert(rn_vk_dispatch_threads(&vk, &dyn, NULL, grid, tooBig) == 5 && rn_vk_dispatch_threads(&vk, &dyn, NULL, grid, tpt10) == 5);
    dyn.push = 32;
    const uint32_t tpt1024[3] = {1024, 1, 1};
    assert(compute_local_fits(&vk, tpt1024, 0));                          // 1024 is the largest the 10-bit field encodes; 1025 never gets there
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static void test_depth_resolve_modes(void) {
    rn_vk vk = {0};
    vk.supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MAX_BIT;
    vk.supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    rn_vk_image both = {.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, .samples = VK_SAMPLE_COUNT_4_BIT};
    rn_vk_image depthOnly = {.aspect = VK_IMAGE_ASPECT_DEPTH_BIT, .samples = VK_SAMPLE_COUNT_4_BIT};
    rn_vk_image stencilOnly = {.aspect = VK_IMAGE_ASPECT_STENCIL_BIT, .samples = VK_SAMPLE_COUNT_4_BIT};
    rn_vk_image dst = {.fmt = VK_FORMAT_D32_SFLOAT_S8_UINT}, dstDepth = {.fmt = VK_FORMAT_D32_SFLOAT}, dstStencil = {.fmt = VK_FORMAT_S8_UINT};
    rn_vk_depth_target t = {.image = &both, .resolve = &dst, .depth_resolve_mode = 0, .stencil_resolve_mode = 0};
    VkResolveModeFlagBits d, s;
    assert(depth_resolve_modes(&vk, &t, &d, &s) && d == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT && s == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);   // equal modes need no independence
    t.depth_resolve_mode = 1;                                                    // MIN: not supported, not replaced by sample 0
    assert(!depth_resolve_modes(&vk, &t, &d, &s));
    t.depth_resolve_mode = 2;                                                    // MAX with sample 0 stencil: different modes need independentResolve
    assert(!depth_resolve_modes(&vk, &t, &d, &s));
    vk.independentResolveNone = VK_TRUE;
    assert(!depth_resolve_modes(&vk, &t, &d, &s));                               // independentResolveNone only covers one plane being NONE
    vk.independentResolve = VK_TRUE;
    assert(depth_resolve_modes(&vk, &t, &d, &s) && d == VK_RESOLVE_MODE_MAX_BIT && s == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    t.depth_resolve_mode = 9;                                                    // unknown
    assert(!depth_resolve_modes(&vk, &t, &d, &s));
    t.depth_resolve_mode = t.stencil_resolve_mode = RN_VK_RESOLVE_NONE;          // both disabled
    assert(!depth_resolve_modes(&vk, &t, &d, &s));
    // one plane disabled on a combined format: needs independentResolveNone or independentResolve
    t.depth_resolve_mode = RN_VK_RESOLVE_NONE; t.stencil_resolve_mode = 0;
    vk.independentResolve = VK_FALSE; vk.independentResolveNone = VK_FALSE;
    assert(!depth_resolve_modes(&vk, &t, &d, &s));
    vk.independentResolveNone = VK_TRUE;
    assert(depth_resolve_modes(&vk, &t, &d, &s) && d == VK_RESOLVE_MODE_NONE && s == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    vk.independentResolveNone = VK_FALSE; vk.independentResolve = VK_TRUE;
    assert(depth_resolve_modes(&vk, &t, &d, &s));
    // a missing aspect is NONE whatever was asked; a single-plane format needs no independence
    vk.independentResolve = VK_FALSE;
    t.image = &depthOnly; t.resolve = &dstDepth; t.depth_resolve_mode = 0; t.stencil_resolve_mode = 2;
    assert(depth_resolve_modes(&vk, &t, &d, &s) && d == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT && s == VK_RESOLVE_MODE_NONE);
    t.image = &stencilOnly; t.resolve = &dstStencil; t.stencil_resolve_mode = 0;
    assert(depth_resolve_modes(&vk, &t, &d, &s) && d == VK_RESOLVE_MODE_NONE && s == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    // a stencil-only view resolving into a combined format: the format's rule applies, one enabled plane needs the independent modes
    t.resolve = &dst;
    assert(!depth_resolve_modes(&vk, &t, &d, &s));
    vk.independentResolveNone = VK_TRUE;
    assert(depth_resolve_modes(&vk, &t, &d, &s) && d == VK_RESOLVE_MODE_NONE && s == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
    vk.independentResolveNone = VK_FALSE;
    t.resolve = &dstStencil;
    t.stencil_resolve_mode = RN_VK_RESOLVE_NONE;
    assert(!depth_resolve_modes(&vk, &t, &d, &s));                               // nothing left to resolve
    t.resolve = NULL;
    assert(!depth_resolve_modes(&vk, &t, &d, &s));

    // the pass itself refuses an unsupported mode before recording anything: no Vulkan callback exists, so any call would crash
    static rn_vk_render_batch batch;
    memset(&batch, 0, sizeof(batch));
    rn_vk pass_vk = {0};
    pass_vk.depthStencilResolve = VK_TRUE;
    pass_vk.supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;     // no MIN
    pass_vk.supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    batch.vk = &pass_vk;
    rn_vk_image src4 = {.aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, .samples = VK_SAMPLE_COUNT_4_BIT, .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT,
        .format = RN_VK_DEPTH32_STENCIL8, .w = 3, .h = 2, .d = 1, .layers = 1, .levels = 1};
    rn_vk_image dst1 = src4;
    dst1.samples = VK_SAMPLE_COUNT_1_BIT;
    rn_vk_depth_target depth = {.image = &src4, .resolve = &dst1, .depth_resolve_mode = 1, .stencil_resolve_mode = 0};
    const unsigned count = batch.count, ops = batch.opCount;
    assert(rn_vk_render_pass_ex(&batch, NULL, 0, &depth, NULL, NULL, 0) == 6);
    assert(batch.count == count && batch.opCount == ops);
    depth.depth_resolve_mode = 9;
    assert(rn_vk_render_pass_ex(&batch, NULL, 0, &depth, NULL, NULL, 0) == 6 && batch.count == count);
}

// A waited image copy taken while this thread already holds recordLock used to deadlock
// WindowServer on the first direct-scanout frame. The copy now refuses that nested call.
static void test_image_copy_while_recording_does_not_deadlock(rn_vk *vk) {
    rn_vk_image src = {.w = 4, .h = 4, .fmt = VK_FORMAT_B8G8R8A8_UNORM};
    rn_vk_image dst = src;
    lock_record(vk);
    assert(rn_vk_record_held_by_self(vk) == 1);
    assert(rn_vk_image_copy(vk, &src, &dst) == 7);
    assert(rn_vk_image_copy_region(vk, &src, &dst, 0, 0, 0, 0, 4, 4) == 7);
    unlock_record(vk);
    assert(rn_vk_record_held_by_self(vk) == 0);
}

// Image-to-image copy regions between views: planes, translated levels and slices, formats, samples, bounds and overlap, all judged before anything is recorded.
static void test_image_copy_regions(void) {
    rn_vk_image sroot = {.levels = 3, .layers = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, .format = RN_VK_DEPTH32_STENCIL8,
        .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT, .texel = 8, .w = 16, .h = 16, .d = 1, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .img = (VkImage)(uintptr_t)1};
    rn_vk_image droot = sroot;
    droot.img = (VkImage)(uintptr_t)2;
    rn_vk_image sv = sroot, dv = droot;
    sv.base = &sroot; sv.level = 1; sv.layer = 1; sv.levels = 1; sv.layers = 2;
    dv.base = &droot; dv.level = 2; dv.layer = 2; dv.levels = 1; dv.layers = 2;
    VkImageCopy r[2];
    uint32_t n;
    // a combined view: one region per plane, in a single command, with the levels and slices translated into the roots
    assert(image_copy_regions(&sv, 0, 1, 1, 1, 0, &dv, 0, 1, 1, 1, 0, 3, 2, 1, r, &n) == 1 && n == 2);
    assert(r[0].srcSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT && r[1].srcSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(r[0].dstSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT && r[1].dstSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(r[0].srcSubresource.mipLevel == 1 && r[0].srcSubresource.baseArrayLayer == 2 && r[0].dstSubresource.mipLevel == 2 && r[0].dstSubresource.baseArrayLayer == 3);
    assert(r[0].srcOffset.x == 1 && r[0].dstOffset.x == 1 && r[0].extent.width == 3 && r[1].extent.height == 2);
    // a stencil-only view copies exactly the stencil plane, not the root's mask
    rn_vk_image ss = sv, ds = dv;
    ss.aspect = ds.aspect = VK_IMAGE_ASPECT_STENCIL_BIT; ss.format = ds.format = RN_VK_X32_STENCIL8;
    assert(image_copy_regions(&ss, 0, 0, 0, 0, 0, &ds, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == 1 && n == 1 && r[0].srcSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT && r[0].dstSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &ds, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);       // a combined view to a stencil-only view
    // formats: the emulated D24 is not D32, a matching emulated pair is fine
    rn_vk_image d24 = dv;
    d24.format = RN_VK_DEPTH24_STENCIL8;
    droot.format = RN_VK_DEPTH24_STENCIL8; droot.fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &d24, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);
    sroot.format = RN_VK_DEPTH24_STENCIL8; sv.format = RN_VK_DEPTH24_STENCIL8;
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &d24, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == 1);
    sroot.format = droot.format = RN_VK_DEPTH32_STENCIL8; sv.format = d24.format = RN_VK_DEPTH32_STENCIL8; dv.format = RN_VK_DEPTH32_STENCIL8;
    droot.fmt = VK_FORMAT_D24_UNORM_S8_UINT;                                                              // different backing formats
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);
    droot.fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    // samples: 4x to 4x copies, a mismatch does not
    sroot.samples = droot.samples = sv.samples = dv.samples = VK_SAMPLE_COUNT_4_BIT;
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == 1 && n == 2);
    dv.samples = VK_SAMPLE_COUNT_1_BIT;
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);
    sroot.samples = droot.samples = sv.samples = dv.samples = VK_SAMPLE_COUNT_1_BIT;
    // out of the view though inside the root, and wrapping additions
    assert(image_copy_regions(&sv, 1, 0, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);
    assert(image_copy_regions(&sv, 0, 2, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);
    sv.level = UINT32_MAX;
    assert(image_copy_regions(&sv, 1, 0, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);
    sv.level = 1;
    sv.layer = UINT32_MAX;
    assert(image_copy_regions(&sv, 0, 1, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 4, 3, 1, r, &n) == -1);
    sv.layer = 1;
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &dv, 0, 0, 0, 0, 0, 1000, 3, 1, r, &n) == -1);        // beyond the mip extent
    // a 2D plane of a 3D image has no mapping here
    rn_vk_image vol = {.levels = 1, .layers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .format = RN_VK_BGRA8, .fmt = VK_FORMAT_B8G8R8A8_UNORM,
        .texel = 4, .w = 8, .h = 8, .d = 4, .viewType = VK_IMAGE_VIEW_TYPE_3D, .img = (VkImage)(uintptr_t)3};
    rn_vk_image plane = vol;
    plane.base = &vol; plane.viewType = VK_IMAGE_VIEW_TYPE_2D;
    rn_vk_image vol2 = vol;
    vol2.img = (VkImage)(uintptr_t)4;
    assert(image_copy_regions(&plane, 0, 0, 0, 0, 0, &vol2, 0, 0, 0, 0, 0, 2, 2, 1, r, &n) == -1);
    assert(image_copy_regions(&vol, 0, 0, 0, 0, 0, &vol2, 0, 0, 0, 0, 0, 2, 2, 2, r, &n) == 1 && n == 1 && r[0].srcSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT);
    // overlap: a colour copy falls back (0), depth, stencil and multisampled copies are invalid
    assert(image_copy_regions(&vol, 0, 0, 0, 0, 0, &vol, 0, 0, 1, 1, 0, 3, 3, 1, r, &n) == 0);
    rn_vk_image alias = vol;
    alias.img = vol.img;                                                                                   // another object over the same backing
    assert(image_copy_regions(&vol, 0, 0, 0, 0, 0, &alias, 0, 0, 1, 1, 0, 3, 3, 1, r, &n) == 0);
    assert(!rn_vk_image_copy_can_encode(&vol, 0, 0, 0, 0, 0, &alias, 0, 0, 1, 1, 0, 3, 3, 1));
    assert(image_copy_regions(&vol, 0, 0, 4, 4, 0, &vol, 0, 0, 0, 0, 0, 3, 3, 1, r, &n) == 1);
    assert(rn_vk_image_copy_can_encode(&vol, 0, 0, 4, 4, 0, &vol, 0, 0, 0, 0, 0, 3, 3, 1));
    assert(image_copy_regions(&sv, 0, 0, 0, 0, 0, &sv, 0, 0, 1, 1, 0, 3, 3, 1, r, &n) == -1);
    rn_vk_image ms = vol;
    ms.samples = VK_SAMPLE_COUNT_4_BIT;
    assert(image_copy_regions(&ms, 0, 0, 0, 0, 0, &ms, 0, 0, 1, 1, 0, 3, 3, 1, r, &n) == -1);
    // a colour image is not a depth image
    assert(image_copy_regions(&vol, 0, 0, 0, 0, 0, &sv, 0, 0, 0, 0, 0, 2, 2, 1, r, &n) == -1);
}

static void test_mipmap_blit_support(void) {
    rn_vk_image image = {.format = RN_VK_RGBA8, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .samples = VK_SAMPLE_COUNT_1_BIT, .levels = 4, .texel = 4};
    rn_vk_render_batch batch = {0};
    assert(!rn_vk_image_mipmaps_can_encode(&image));
    assert(rn_vk_render_batch_generate_mipmaps(&batch, &image) == 0);
    image.linearBlit = 1;
    assert(rn_vk_image_mipmaps_can_encode(&image));
    image.levels = 1;
    assert(!rn_vk_image_mipmaps_can_encode(&image));
    assert(rn_vk_render_batch_generate_mipmaps(&batch, &image) == 1);
    image.levels = 4;
    image.samples = VK_SAMPLE_COUNT_4_BIT;
    assert(!rn_vk_image_mipmaps_can_encode(&image));
    assert(rn_vk_render_batch_generate_mipmaps(&batch, &image) == -1);
}

static void test_depth_copy_layout(void) {
    rn_vk_image root = {.levels = 3, .layers = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
        .format = RN_VK_DEPTH32_STENCIL8, .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT, .w = 16, .h = 16, .d = 1, .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY};
    rn_vk_image view = root;
    view.base = &root; view.level = 1; view.layer = 1; view.levels = 1; view.layers = 2;
    rn_vk_buffer buf = {.size = 4096};
    rn_buffer_image_copy c;
    assert(buffer_image_copy_layout_aspect(&view, 0, 1, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == 1);
    assert(c.region.imageSubresource.mipLevel == 1 && c.region.imageSubresource.baseArrayLayer == 2 && c.region.imageSubresource.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 8, 0, RN_VK_BLIT_ASPECT_STENCIL, &c) == 1 && c.region.imageSubresource.mipLevel == 1);
    // outside the view, though inside the root; wrapped indices
    assert(buffer_image_copy_layout_aspect(&view, 1, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    assert(buffer_image_copy_layout_aspect(&view, 0, 2, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    assert(buffer_image_copy_layout_aspect(&view, UINT32_MAX, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    assert(buffer_image_copy_layout_aspect(&view, 0, UINT32_MAX, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    view.layer = UINT32_MAX;
    assert(buffer_image_copy_layout_aspect(&view, 0, 1, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    view.layer = 1;
    // unaligned offsets are not one direct copy (0), a missing, unknown or wrong plane is invalid (-1)
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 1, 8, 0, RN_VK_BLIT_ASPECT_STENCIL, &c) == 0);
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 2, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == 0);
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEFAULT, &c) == -1);
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, 7, &c) == -1);
    rn_vk_image stencilOnly = view;
    stencilOnly.aspect = VK_IMAGE_ASPECT_STENCIL_BIT;
    assert(buffer_image_copy_layout_aspect(&stencilOnly, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    assert(buffer_image_copy_layout_aspect(&stencilOnly, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 8, 0, RN_VK_BLIT_ASPECT_STENCIL, &c) == 1);
    // D24S8 emulated on D32S8: the stencil plane copies, the depth plane is refused; native D24 copies both
    root.format = RN_VK_DEPTH24_STENCIL8;
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 8, 0, RN_VK_BLIT_ASPECT_STENCIL, &c) == 1);
    root.fmt = VK_FORMAT_D24_UNORM_S8_UINT;
    assert(buffer_image_copy_layout_aspect(&view, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 16, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == 1);
    root.format = RN_VK_DEPTH32_STENCIL8; root.fmt = VK_FORMAT_D32_SFLOAT_S8_UINT;
    // multisampled and buffer views are never copied here; neither is an explicit plane of a colour image
    rn_vk_image msaa = view;
    msaa.samples = VK_SAMPLE_COUNT_4_BIT;
    assert(buffer_image_copy_layout_aspect(&msaa, 0, 0, 0, 0, 0, 3, 2, 1, &buf, 4, 8, 0, RN_VK_BLIT_ASPECT_STENCIL, &c) == -1);
    rn_vk_image color = {.levels = 1, .layers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .format = RN_VK_BGRA8, .texel = 4, .w = 8, .h = 8, .d = 1};
    assert(buffer_image_copy_layout_aspect(&color, 0, 0, 0, 0, 0, 2, 2, 1, &buf, 0, 8, 0, RN_VK_BLIT_ASPECT_DEFAULT, &c) == 1);
    assert(buffer_image_copy_layout_aspect(&color, 0, 0, 0, 0, 0, 2, 2, 1, &buf, 0, 8, 0, RN_VK_BLIT_ASPECT_DEPTH, &c) == -1);
    assert(rn_vk_buffer_image_copy_can_encode(&color, 0, 0, 0, 0, 0, 2, 2, 1, &buf, 4, 12, 0, RN_VK_BLIT_ASPECT_DEFAULT));
    assert(!rn_vk_buffer_image_copy_can_encode(&color, 0, 0, 0, 0, 0, 2, 2, 1, &buf, 4, 13, 0, RN_VK_BLIT_ASPECT_DEFAULT));
    assert(!rn_vk_buffer_image_copy_can_encode(&color, 0, 0, 0, 0, 0, 2, 2, 1, &buf, 1, 12, 0, RN_VK_BLIT_ASPECT_DEFAULT));
    assert(!rn_vk_buffer_image_copy_can_encode(&color, 0, 0, 0, 0, 0, 2, 2, 1, &buf, buf.size - 4, 12, 0, RN_VK_BLIT_ASPECT_DEFAULT));
    // a 2D slice view of a 3D image has no Z mapping
    rn_vk_image vol = {.levels = 1, .layers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .format = RN_VK_BGRA8, .texel = 4, .w = 8, .h = 8, .d = 4,
        .viewType = VK_IMAGE_VIEW_TYPE_3D};
    rn_vk_image slab = vol;
    slab.base = &vol; slab.viewType = VK_IMAGE_VIEW_TYPE_2D;
    assert(buffer_image_copy_layout_aspect(&slab, 0, 0, 0, 0, 0, 2, 2, 1, &buf, 0, 8, 0, RN_VK_BLIT_ASPECT_DEFAULT, &c) == -1);
    assert(buffer_image_copy_layout_aspect(&vol, 0, 0, 0, 0, 0, 2, 2, 1, &buf, 0, 8, 0, RN_VK_BLIT_ASPECT_DEFAULT, &c) == 1);

    // No raw host path where the mirror would be wrong. The vk object has no callbacks at all: any call into the device would crash, and a fake stage would be dereferenced.
    rn_vk vk = {0};
    rn_vk_buffer *fakeStage = (rn_vk_buffer *)(uintptr_t)0x10;
    vol.stage = fakeStage; vol.hostStale = 1;
    assert(is_3d_slice_view(&slab) && !is_3d_slice_view(&vol));
    assert(rn_vk_image_subresource(&slab, 0, 0, NULL) == NULL);
    assert(rn_vk_image_sync_to_host(&vk, &slab) == 0);
    vol.stage = NULL;
    // a combined or multisampled image never gets a raw mirror, lazily or on demand
    rn_vk_image priv = root;
    priv.base = NULL; priv.lazySurface = 1; priv.stage = NULL;
    assert(!image_allows_raw_mirror(&priv) && rn_vk_image_ensure_staging(&vk, &priv) == 0 && priv.stage == NULL);
    assert(rn_vk_image_sync_to_host(&vk, &priv) == 0 && rn_vk_image_subresource(&priv, 0, 0, NULL) == NULL);
    rn_vk_image priv4 = color;
    priv4.samples = VK_SAMPLE_COUNT_4_BIT; priv4.lazySurface = 1;
    assert(!image_allows_raw_mirror(&priv4) && rn_vk_image_ensure_staging(&vk, &priv4) == 0 && priv4.stage == NULL);
    // but a realized GPU render target of those kinds is prepared without allocating one
    priv.view = (VkImageView)(uintptr_t)0x20; priv4.view = (VkImageView)(uintptr_t)0x21;
    priv.dirty = priv4.dirty = 1;
    assert(rn_vk_image_prepare_target(&vk, &priv) == 1 && priv.stage == NULL && !priv.dirty);
    assert(rn_vk_image_prepare_target(&vk, &priv4) == 1 && priv4.stage == NULL && !priv4.dirty);
    assert(image_allows_raw_mirror(&color) && image_allows_raw_mirror(&vol));
}

static void test_pooled_buffer_ranges(void) {
    rn_vk vk = {0};
    vk.storageAlign = 4;
    rn_vk_buffer pooled = {.buf = (VkBuffer)(uintptr_t)0x41, .size = 64, .capacity = 256};   // a 64-byte request served from a 256-byte class
    const unsigned kinds[1] = {RN_VK_BUFFER}, binds[1] = {0}, counts[1] = {1};
    VkDescriptorBufferInfo bi[1]; VkDescriptorImageInfo ii[1]; VkBufferView views[1]; VkWriteDescriptorSet w[1];
    rn_vk_image *in[1], *out[1];
    unsigned nin = 0, nout = 0;
    rn_vk_arg a = {.buffer = &pooled, .offset = 64};
    assert(fill_writes(&vk, "test", 1, kinds, binds, counts, NULL, NULL, &a, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 4);
    a.offset = 60;
    assert(fill_writes(&vk, "test", 1, kinds, binds, counts, NULL, NULL, &a, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 0);
    assert(bi[0].offset == 60 && bi[0].range == 4);
    const uint8_t dyn[1] = {1};
    a.dynamic_range = 4;
    assert(fill_writes(&vk, "test", 1, kinds, binds, counts, NULL, dyn, &a, (VkDescriptorSet)1, VK_NULL_HANDLE, bi, ii, views, w, in, &nin, out, &nout) == 0);
    assert(w[0].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC && bi[0].offset == 0 && bi[0].range == 4);
}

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
    // Simulator stencil masks omit the fragment stage while retaining colors.
    rdesc.fs = NULL;
    rdesc.fs_bytes = 0;
    rn_vk_render *maskOnly = rn_vk_render_create(&svk, &rdesc);
    assert(maskOnly && !maskOnly->fs);
    assert(tier1Mock.lastStageCount == 1 && tier1Mock.lastDepthRef == 2 && !maskOnly->blendEnabled &&
           tier1Mock.lastBlendAttCount == 4);
    for (uint32_t i = 0; i < 4; i++) assert(!tier1Mock.lastBlendEnable[i] && !tier1Mock.lastWriteMask[i]);
    rn_vk_render_destroy(&svk, maskOnly);
    rdesc.fs = dummySpv;
    rdesc.fs_bytes = sizeof(dummySpv);
    rn_vk_render *rpStrip = rn_vk_render_create(&svk, &rdesc);
    assert(rpStrip);
    assert(tier1Mock.lastRpAttCount == 3 && tier1Mock.lastSubpassColorCount == 4);
    assert(tier1Mock.lastColorRef[0] == VK_ATTACHMENT_UNUSED && tier1Mock.lastColorRef[1] == 0);
    assert(tier1Mock.lastColorRef[2] == VK_ATTACHMENT_UNUSED && tier1Mock.lastColorRef[3] == 1);
    assert(tier1Mock.lastDepthRef == 2);
    assert(tier1Mock.lastPrimRestart == VK_TRUE);
    assert(tier1Mock.lastBlendAttCount == 4 && tier1Mock.lastBlendEnable[0] == VK_FALSE &&
           tier1Mock.lastBlendEnable[1] == VK_TRUE && tier1Mock.lastBlendEnable[3] == VK_FALSE);
    assert(tier1Mock.lastStageCount == 2 && tier1Mock.lastWriteMask[1] == 15 && tier1Mock.lastWriteMask[3] == 15);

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

    // Vertex layouts: a zero static stride stays zero, and a constant step function keeps stride 0 when a draw overrides the stride.
    svk.eds = 1;
    svk.CmdBindVertexBuffers = t1_bind_vb;
    svk.CmdBindVertexBuffers2EXT = t1_bind_vb2;
    rn_vk_buffer vbuf = {.buf = (VkBuffer)(uintptr_t)0x77, .size = 4096};
    const rn_vk_vattr vattrs[3] = {{0, 0, VK_FORMAT_R32_SFLOAT, 0}, {1, 1, VK_FORMAT_R32_SFLOAT, 0}, {2, 2, VK_FORMAT_R32_SFLOAT, 0}};
    const rn_vk_vlayout vlayouts[3] = {
        {.binding = 0, .stride = 0, .constant_step = 1},
        {.binding = 1, .stride = 16},
        {.binding = 2, .stride = 0}};
    rn_vk_vbuf vbufs[RN_VK_MAX_VERTEX_BINDINGS];
    for (unsigned i = 0; i < RN_VK_MAX_VERTEX_BINDINGS; i++) vbufs[i] = (rn_vk_vbuf){&vbuf, 0};
    rdesc.topology = 3;
    rdesc.nvattr = 3; rdesc.vattrs = vattrs;
    rdesc.nvlayout = 3; rdesc.vlayouts = vlayouts;
    rdesc.dynamic_vstride = 1;
    rn_vk_render *dynPipe = rn_vk_render_create(&svk, &rdesc);
    assert(dynPipe && dynPipe->dynamicVstride && tier1Mock.lastBindingCount == 3);
    assert(tier1Mock.lastBindingStride[0] == 0 && tier1Mock.lastBindingStride[1] == 16 && tier1Mock.lastBindingStride[2] == 0);
    rn_vk_draw vdraw = {.pipe = dynPipe, .vertex_count = 3, .instance_count = 1, .vbufs = vbufs};
    batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &vdraw, 1) == 0);
    assert(tier1Mock.bind2Calls == 1 && !tier1Mock.bind1Calls);
    assert(tier1Mock.bindFirst[0] == 0 && tier1Mock.bindCount[0] == 3);
    assert(tier1Mock.bind2Stride[0] == 0 && tier1Mock.bind2Stride[1] == 16 && tier1Mock.bind2Stride[2] == 0);

    // Repeating a draw changes nothing. Overrides change only slots 1 and 2,
    // then two disjoint buffer changes must leave slot 1 untouched.
    rn_vk_draw vdraws[5] = {vdraw, vdraw};
    for (unsigned i = 0; i < 3; i++) { vdraw.has_vstride[i] = 1; vdraw.vstrides[i] = 64 - 16 * i; }
    vdraws[2] = vdraw;
    rn_vk_buffer alt = {.buf = (VkBuffer)(uintptr_t)0x78, .size = 4096};
    rn_vk_vbuf changed[RN_VK_MAX_VERTEX_BINDINGS] = {{&alt, 8}, {&vbuf, 0}, {&vbuf, 32}};
    vdraws[3] = vdraw;
    vdraws[3].vbufs = changed;
    vdraws[4] = vdraws[3];
    tier1Mock.bind2Calls = 0;
    assert(!rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, vdraws, 5));
    assert(tier1Mock.bind2Calls == 4 && !tier1Mock.bind1Calls);
    assert(tier1Mock.bindFirst[0] == 0 && tier1Mock.bindCount[0] == 3);
    assert(tier1Mock.bindFirst[1] == 1 && tier1Mock.bindCount[1] == 2);
    assert(tier1Mock.bindFirst[2] == 0 && tier1Mock.bindCount[2] == 1);
    assert(tier1Mock.bindFirst[3] == 2 && tier1Mock.bindCount[3] == 1);
    for (unsigned i = 0; i < 3; i++) {
        assert(tier1Mock.boundVb[i] == changed[i].buffer->buf);
        assert(tier1Mock.boundOff[i] == changed[i].offset);
    }
    assert(tier1Mock.bind2Stride[0] == 0 && tier1Mock.bind2Stride[1] == 48 && tier1Mock.bind2Stride[2] == 32);
    rdesc.dynamic_vstride = 0;
    rn_vk_render *staticPipe = rn_vk_render_create(&svk, &rdesc);
    assert(staticPipe && !staticPipe->dynamicVstride && tier1Mock.lastBindingStride[2] == 0);
    vdraws[1].pipe = staticPipe;
    tier1Mock.bind2Calls = 0;
    assert(!rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, vdraws, 3));
    assert(tier1Mock.bind2Calls == 2 && tier1Mock.bind1Calls == 1);
    for (unsigned i = 0; i < 3; i++) assert(tier1Mock.bindFirst[i] == 0 && tier1Mock.bindCount[i] == 3);

    // Without the dynamic entry point, unsorted slots 5, 30 and 31 form
    // two static ranges. No missing slot may be read or bound.
    svk.CmdBindVertexBuffers2EXT = NULL;
    const rn_vk_vlayout sparseLayouts[] = {{.binding = 31}, {.binding = 5}, {.binding = 30}};
    const rn_vk_vattr sparseAttrs[] = {{0, 31, VK_FORMAT_R32_SFLOAT, 0}, {1, 5, VK_FORMAT_R32_SFLOAT, 0},
                                      {2, 30, VK_FORMAT_R32_SFLOAT, 0}};
    rdesc.vlayouts = sparseLayouts;
    rdesc.vattrs = sparseAttrs;
    rdesc.dynamic_vstride = 1;
    rn_vk_render *sparsePipe = rn_vk_render_create(&svk, &rdesc);
    assert(sparsePipe && !sparsePipe->dynamicVstride);
    rn_vk_vbuf sparseVbs[RN_VK_MAX_VERTEX_BINDINGS] = {[5] = {&vbuf, 24}, [31] = {&alt, 72}};
    rn_vk_draw sparseDraw = {.pipe = sparsePipe, .vertex_count = 3, .vbufs = sparseVbs};
    tier1Mock.bind1Calls = tier1Mock.bind2Calls = 0;
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &sparseDraw, 1) == 6);
    assert(!tier1Mock.bind1Calls && !tier1Mock.bind2Calls);
    sparseVbs[30] = (rn_vk_vbuf){&vbuf, 48};
    assert(!rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &sparseDraw, 1));
    assert(tier1Mock.bind1Calls == 2 && !tier1Mock.bind2Calls);
    assert(tier1Mock.bindFirst[0] == 5 && tier1Mock.bindCount[0] == 1);
    assert(tier1Mock.bindFirst[1] == 30 && tier1Mock.bindCount[1] == 2);
    assert(tier1Mock.boundVb[5] == vbuf.buf && tier1Mock.boundOff[5] == 24);
    assert(tier1Mock.boundVb[30] == vbuf.buf && tier1Mock.boundOff[30] == 48);
    assert(tier1Mock.boundVb[31] == alt.buf && tier1Mock.boundOff[31] == 72);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, sparsePipe);
    rn_vk_render_destroy(&svk, dynPipe);
    rn_vk_render_destroy(&svk, staticPipe);
    svk.CmdBindVertexBuffers2EXT = t1_bind_vb2;
    rdesc.dynamic_vstride = 0;

    // Dynamic viewport and scissor counts: the shorter side is broadcast, defaults are the 16x16 target, the viewport is flipped.
    svk.multiViewport = VK_TRUE;
    svk.CmdSetViewportWithCountEXT = t1_vp_count;
    svk.CmdSetScissorWithCountEXT = t1_sc_count;
    rdesc.nvattr = 0; rdesc.vattrs = NULL; rdesc.nvlayout = 0; rdesc.vlayouts = NULL;
    rdesc.multi_viewport = 1;
    rn_vk_render *multiPipe = rn_vk_render_create(&svk, &rdesc);
    assert(multiPipe && multiPipe->multiViewport);
    rdesc.multi_viewport = 0;
    rn_vk_render *singlePipe = rn_vk_render_create(&svk, &rdesc);
    assert(singlePipe && !singlePipe->multiViewport);
    rn_vk_draw cdraw = {.pipe = multiPipe, .vertex_count = 3, .instance_count = 1};
    batch = rn_vk_render_batch_begin(&svk);
    assert(batch);
    cdraw.nviewports = 2; cdraw.nscissors = 2;
    cdraw.viewports[0][2] = 8; cdraw.viewports[0][3] = 8; cdraw.viewports[0][5] = 1;
    cdraw.viewports[1][0] = 8; cdraw.viewports[1][1] = 2; cdraw.viewports[1][2] = 4; cdraw.viewports[1][3] = 6; cdraw.viewports[1][5] = 1;
    cdraw.scissors[0][2] = 8; cdraw.scissors[0][3] = 8;
    cdraw.scissors[1][0] = 8; cdraw.scissors[1][1] = 8; cdraw.scissors[1][2] = 4; cdraw.scissors[1][3] = 4;
    memset(&countMock, 0, sizeof(countMock));
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &cdraw, 1) == 0);
    assert(countMock.vpCalls == 1 && countMock.scCalls == 1 && countMock.vpCount == 2 && countMock.scCount == 2);
    assert(countMock.vps[0].x == 0 && countMock.vps[0].y == 8 && countMock.vps[0].width == 8 && countMock.vps[0].height == -8);
    assert(countMock.vps[1].x == 8 && countMock.vps[1].y == 8 && countMock.vps[1].width == 4 && countMock.vps[1].height == -6);
    assert(countMock.scs[1].offset.x == 8 && countMock.scs[1].offset.y == 8 && countMock.scs[1].extent.width == 4);

    cdraw.nscissors = 0;                                   // viewports only: the scissor defaults to the target, in every entry
    memset(&countMock, 0, sizeof(countMock));
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &cdraw, 1) == 0);
    assert(countMock.vpCount == 2 && countMock.scCount == 2);
    for (unsigned i = 0; i < 2; i++) assert(countMock.scs[i].offset.x == 0 && countMock.scs[i].extent.width == 16 && countMock.scs[i].extent.height == 16);
    assert(countMock.vps[1].x == 8);

    cdraw.nviewports = 0; cdraw.nscissors = 2;             // scissors only: the viewport defaults to the target, flipped, in every entry
    memset(&countMock, 0, sizeof(countMock));
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &cdraw, 1) == 0);
    assert(countMock.vpCount == 2 && countMock.scCount == 2);
    for (unsigned i = 0; i < 2; i++) assert(countMock.vps[i].x == 0 && countMock.vps[i].y == 16 && countMock.vps[i].width == 16 && countMock.vps[i].height == -16 && countMock.vps[i].maxDepth == 1.0f);
    assert(countMock.scs[1].offset.x == 8);

    cdraw.nviewports = 1; cdraw.nscissors = 3;             // one viewport and several scissors: the viewport repeats
    memset(&countMock, 0, sizeof(countMock));
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &cdraw, 1) == 0);
    assert(countMock.vpCount == 3 && countMock.scCount == 3);
    for (unsigned i = 0; i < 3; i++) assert(countMock.vps[i].width == 8 && countMock.vps[i].y == 8);

    memset(&countMock, 0, sizeof(countMock));
    cdraw.nviewports = 2; cdraw.nscissors = 3;             // conflicting plural counts
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &cdraw, 1) == 5);
    cdraw.nviewports = 17; cdraw.nscissors = 0;            // beyond the limit
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &cdraw, 1) == 5);
    cdraw.pipe = singlePipe; cdraw.nviewports = 2; cdraw.nscissors = 2;   // a pipeline without multi viewport
    assert(rn_vk_render_pass_attachments(batch, sparseTargets, 4, &dtarget, &cdraw, 1) == 5);
    assert(!countMock.vpCalls && !countMock.scCalls);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, multiPipe);
    rn_vk_render_destroy(&svk, singlePipe);

    // Instance divisors: bounded by the device maximum; zero needs the zero-divisor feature; 1 needs no feature.
    rn_vk_vlayout dl[1] = {{.binding = 0, .stride = 16, .per_instance = 1, .divisor = 4, .has_divisor = 1}};
    rdesc.nvattr = 1; rdesc.vattrs = vattrs; rdesc.nvlayout = 1; rdesc.vlayouts = dl;
    svk.vertexDivisor = VK_TRUE; svk.vertexZeroDivisor = VK_FALSE; svk.maxVertexDivisor = 4;
    rn_vk_render *divPipe = rn_vk_render_create(&svk, &rdesc);
    assert(divPipe && tier1Mock.divisorCount == 1 && tier1Mock.divisorBinding[0] == 0 && tier1Mock.divisorValue[0] == 4);
    rn_vk_render_destroy(&svk, divPipe);
    dl[0].divisor = 5;
    assert(!rn_vk_render_create(&svk, &rdesc));
    dl[0].divisor = 0;
    assert(!rn_vk_render_create(&svk, &rdesc));
    svk.vertexZeroDivisor = VK_TRUE;
    divPipe = rn_vk_render_create(&svk, &rdesc);
    assert(divPipe && tier1Mock.divisorCount == 1 && tier1Mock.divisorBinding[0] == 0 && tier1Mock.divisorValue[0] == 0);
    rn_vk_render_destroy(&svk, divPipe);
    svk.vertexDivisor = VK_FALSE; svk.vertexZeroDivisor = VK_FALSE;
    dl[0].divisor = 1;
    divPipe = rn_vk_render_create(&svk, &rdesc);
    assert(divPipe && tier1Mock.divisorCount == 0);
    rn_vk_render_destroy(&svk, divPipe);
    dl[0].divisor = 2;
    assert(!rn_vk_render_create(&svk, &rdesc));

    // Framebuffer fetch gate: every pass of a three-slot sparse pipeline (slot 1 a hole) has the same input attachments [0, UNUSED, 1], plain or fetch; without the gate there are none
    // and a fetch pipeline is refused; an input at the hole or past the targets is refused.
    rn_vk_render_desc fd = {.vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 3, .target_formats = {RN_VK_RGBA8, 0, RN_VK_RGBA8}, .topology = 3, .samples = 1, .blend = {[0] = {.write_mask = 15}, [2] = {.write_mask = 15}}};
    rn_vk_binding finput = {.binding = 5, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 2};
    assert(color_target_usage(&svk) == VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    svk.fetchInputLimit = 0;
    rn_vk_render *offPlain = rn_vk_render_create(&svk, &fd);
    assert(offPlain && tier1Mock.lastInputCount == 0);
    rn_vk_render_destroy(&svk, offPlain);
    fd.nfbind = 1; fd.fbinds = &finput;
    assert(!rn_vk_render_create(&svk, &fd));
    svk.fetchInputLimit = 4;
    assert(color_target_usage(&svk) == (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT));
    rn_vk_render *onFetch = rn_vk_render_create(&svk, &fd);
    assert(onFetch && onFetch->n_in == 1 && onFetch->inputColor[0] == 2);
    assert(tier1Mock.lastInputCount == 3 && tier1Mock.lastInputRef[0] == 0 && tier1Mock.lastInputRef[1] == VK_ATTACHMENT_UNUSED && tier1Mock.lastInputRef[2] == 1);
    assert(tier1Mock.lastDependencyCount == 2);                                   // the framebuffer-local dependency and the draw-order one
    rn_vk_render_destroy(&svk, onFetch);
    fd.nfbind = 0; fd.fbinds = NULL;
    rn_vk_render *onPlain = rn_vk_render_create(&svk, &fd);
    assert(onPlain && onPlain->n_in == 0 && !onPlain->fetchPass && tier1Mock.lastInputCount == 0);
    rn_vk_render_destroy(&svk, onPlain);
    fd.nfbind = 1; fd.fbinds = &finput;
    finput.input_attachment_index = 1;                                            // the hole
    assert(!rn_vk_render_create(&svk, &fd));
    finput.input_attachment_index = 3;                                            // past the targets
    assert(!rn_vk_render_create(&svk, &fd));
    finput.input_attachment_index = 2;
    svk.fetchInputLimit = 2;                                                      // fewer inputs than targets
    assert(!rn_vk_render_create(&svk, &fd));
    rn_vk_binding vinput = finput;
    fd.nfbind = 0; fd.fbinds = NULL; fd.nvbind = 1; fd.vbinds = &vinput;          // not a fragment binding
    svk.fetchInputLimit = 4;
    assert(!rn_vk_render_create(&svk, &fd));
    svk.fetchInputLimit = 0;

    // Ordered fetch: the subpass flag only for the canonical fetch pass (plain and fetch pipelines, and the clear variant), the blend flag only for fetch pipelines, neither without the feature.
    fd.nvbind = 0; fd.vbinds = NULL;
    finput.input_attachment_index = 2;
    svk.fetchInputLimit = 4;
    svk.orderedFetch = VK_FALSE;
    fd.nfbind = 1; fd.fbinds = &finput;
    rn_vk_render *unorderedFetch = rn_vk_render_create(&svk, &fd);
    assert(unorderedFetch && tier1Mock.lastSubpassFlags == 0 && tier1Mock.lastBlendFlags == 0);
    rn_vk_render_destroy(&svk, unorderedFetch);
    svk.orderedFetch = VK_TRUE;
    assert(rn_vk_supports_ordered_fetch(&svk));
    rn_vk_render *orderedFetch = rn_vk_render_create(&svk, &fd);
    assert(orderedFetch && tier1Mock.lastSubpassFlags == VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT &&
           tier1Mock.lastBlendFlags == VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT);
    assert(create_render_pass(&svk, orderedFetch, 1) != VK_NULL_HANDLE &&
           tier1Mock.lastSubpassFlags == VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT);   // the clear variant
    rn_vk_render_destroy(&svk, orderedFetch);
    fd.nfbind = 0; fd.fbinds = NULL;
    rn_vk_render *orderedPlain = rn_vk_render_create(&svk, &fd);
    assert(orderedPlain && !orderedPlain->fetchPass && tier1Mock.lastSubpassFlags == 0 && tier1Mock.lastBlendFlags == 0);
    rn_vk_render_destroy(&svk, orderedPlain);
    svk.fetchInputLimit = 0;                                                      // no gate: the feature is not used even when the device has it
    assert(!rn_vk_supports_ordered_fetch(&svk));
    svk.orderedFetch = VK_FALSE;

    // The descriptor limit and a repeated binding number are checked apart from the target count.
    svk.fetchInputLimit = 4;
    rn_vk_binding twice[2] = {{.binding = 5, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 0},
                              {.binding = 5, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 2}};
    fd.nfbind = 2; fd.fbinds = twice;
    assert(!rn_vk_render_create(&svk, &fd));                                      // the same binding twice in the input set
    twice[1].binding = 6;
    rn_vk_render *two = rn_vk_render_create(&svk, &fd);
    assert(two && two->n_in == 2);
    rn_vk_render_destroy(&svk, two);
    svk.fetchInputLimit = 3;                                                      // three targets fit, and two inputs fit
    two = rn_vk_render_create(&svk, &fd);
    assert(two);
    rn_vk_render_destroy(&svk, two);
    rn_vk_binding many[3] = {{.binding = 1, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 0},
                             {.binding = 2, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 0},
                             {.binding = 3, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 2}};
    svk.fetchInputLimit = 3;
    fd.nfbind = 3; fd.fbinds = many;
    two = rn_vk_render_create(&svk, &fd);
    assert(two);                                                                  // three descriptors, three allowed
    rn_vk_render_destroy(&svk, two);
    rn_vk_binding four[4] = {many[0], many[1], many[2], {.binding = 4, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 0}};
    fd.nfbind = 4; fd.fbinds = four;
    assert(!rn_vk_render_create(&svk, &fd));                                      // four descriptors over a limit of three, though only two colours exist
    svk.fetchInputLimit = 0;
    fd.nfbind = 0; fd.fbinds = NULL;

    // Visibility needs every query command and, for a counting result, the precise feature; without them the pass is refused before anything is recorded.
    rdesc.nvattr = 0; rdesc.vattrs = NULL; rdesc.nvlayout = 0; rdesc.vlayouts = NULL;
    rn_vk_render *visPipe = rn_vk_render_create(&svk, &rdesc);
    assert(visPipe);
    rn_vk_buffer visBuf = {.buf = (VkBuffer)(uintptr_t)0x66, .size = 64};
    const rn_vk_pass_extra visExtra = {.visibility_buffer = &visBuf};
    rn_vk_draw vdr = {.pipe = visPipe, .vertex_count = 3, .instance_count = 1, .visibility_mode = 1};
    assert(!rn_vk_supports_occlusion_query(&svk));
    batch = rn_vk_render_batch_begin(&svk);
    assert(batch);
    assert(rn_vk_render_pass_ex(batch, sparseTargets, 4, &dtarget, &visExtra, &vdr, 1) == 4);       // no query commands in the mock
    assert(!occlusion_mode_ok(&svk, 1) && !occlusion_mode_ok(&svk, 2));
    svk.CreateQueryPool = t1_create_qp; svk.DestroyQueryPool = t1_destroy_qp; svk.CmdResetQueryPool = t1_reset_qp;
    svk.CmdBeginQuery = t1_begin_q; svk.CmdEndQuery = t1_end_q; svk.CmdCopyQueryPoolResults = t1_copy_q;
    svk.occlusionQueryPrecise = VK_FALSE;                     // every command present: a boolean result is possible, a counting one is not
    assert(occlusion_mode_ok(&svk, 1) && !occlusion_mode_ok(&svk, 2) && !occlusion_mode_ok(&svk, 3) && !occlusion_mode_ok(&svk, 0));
    assert(!rn_vk_supports_occlusion_query(&svk));
    vdr.visibility_mode = 2;
    assert(rn_vk_render_pass_ex(batch, sparseTargets, 4, &dtarget, &visExtra, &vdr, 1) == 4);
    vdr.visibility_mode = 3;
    assert(rn_vk_render_pass_ex(batch, sparseTargets, 4, &dtarget, &visExtra, &vdr, 1) == 4);
    svk.occlusionQueryPrecise = VK_TRUE;
    assert(occlusion_mode_ok(&svk, 2) && rn_vk_supports_occlusion_query(&svk));
    svk.CmdEndQuery = NULL;                                   // one missing command blocks both modes
    assert(!occlusion_mode_ok(&svk, 1) && !occlusion_mode_ok(&svk, 2) && !rn_vk_supports_occlusion_query(&svk));
    vdr.visibility_mode = 1;
    assert(rn_vk_render_pass_ex(batch, sparseTargets, 4, &dtarget, &visExtra, &vdr, 1) == 4);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, visPipe);

    rn_vk_render_destroy(&svk, rpStrip);
    rn_vk_render_destroy(&svk, rpList);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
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
    (void)cb; (void)vc; (void)ic; (void)fv; (void)fi;
    const unsigned cur = dynMock.drawIdx++;
    if (cur + 1 < 4) {
        dynMock.topo[cur + 1] = dynMock.topo[cur];
        dynMock.primRestart[cur + 1] = dynMock.primRestart[cur];
        dynMock.cull[cur + 1] = dynMock.cull[cur];
        dynMock.face[cur + 1] = dynMock.face[cur];
        dynMock.depthTest[cur + 1] = dynMock.depthTest[cur];
        dynMock.depthWrite[cur + 1] = dynMock.depthWrite[cur];
        dynMock.depthCmp[cur + 1] = dynMock.depthCmp[cur];
        dynMock.stencilTest[cur + 1] = dynMock.stencilTest[cur];
        dynMock.stencilCmpMask[cur + 1] = dynMock.stencilCmpMask[cur];
        dynMock.stencilWriteMask[cur + 1] = dynMock.stencilWriteMask[cur];
    }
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

    // Per-app pipeline cache path contains sanitized progname and distinct legacy fallback (ADA-017).
    char ppath[1024], lpath[1024];
    pipecache_paths(ppath, sizeof(ppath), lpath, sizeof(lpath));
    assert(strstr(ppath, "rednavi-pipecache-") != NULL && strstr(ppath, ".bin") != NULL);
    assert(strstr(ppath, "metal_pipeline_test") != NULL);
    assert(strcmp(ppath, lpath) != 0);

    // Sanitization strips slashes/control chars and leading dots so no path traversal is possible.
    {
        char tag[32];
        pipecache_sanitize_name("../../etc/passwd", tag, sizeof(tag));
        assert(tag[0] != '\0' && tag[0] != '.' && strchr(tag, '/') == NULL);
        pipecache_sanitize_name(".hidden", tag, sizeof(tag));
        assert(strcmp(tag, "hidden") == 0);
        pipecache_sanitize_name("...", tag, sizeof(tag));
        assert(strcmp(tag, "app") == 0);
        pipecache_sanitize_name("", tag, sizeof(tag));
        assert(strcmp(tag, "app") == 0);
        pipecache_sanitize_name("Chrome Helper (GPU)", tag, sizeof(tag));
        assert(strcmp(tag, "Chrome_Helper__GPU_") == 0);
    }

    // pipecache_read_file accepts 0600 regular files and rejects symlinks, group/world-writable, empty and dirs.
    {
        char dir[128], good[192], link[192], empty[192];
        snprintf(dir, sizeof(dir), "/tmp/rn_pcache_test_%d", (int)getpid());
        assert(mkdir(dir, 0700) == 0);
        snprintf(good, sizeof(good), "%s/cache.bin", dir);
        snprintf(link, sizeof(link), "%s/link.bin", dir);
        snprintf(empty, sizeof(empty), "%s/empty.bin", dir);

        const uint8_t payload[8] = {0x50, 0x43, 0x41, 0x43, 0x48, 0x45, 0x30, 0x31};
        FILE *f = fopen(good, "wb");
        assert(f != NULL && fwrite(payload, 1, sizeof(payload), f) == sizeof(payload));
        fclose(f);
        assert(chmod(good, 0600) == 0);

        size_t len = 0;
        struct timespec mt = {0};
        void *got = pipecache_read_file(good, &len, &mt);
        assert(got != NULL && len == sizeof(payload) && memcmp(got, payload, sizeof(payload)) == 0);
        free(got);

        // Reject group-writable and world-writable files.
        assert(chmod(good, 0620) == 0);
        assert(pipecache_read_file(good, &len, NULL) == NULL && len == 0);
        assert(chmod(good, 0602) == 0);
        assert(pipecache_read_file(good, &len, NULL) == NULL && len == 0);
        assert(chmod(good, 0600) == 0);

        // Reject symlink (O_NOFOLLOW) and directory and empty file.
        assert(symlink(good, link) == 0);
        assert(pipecache_read_file(link, &len, NULL) == NULL && len == 0);
        assert(pipecache_read_file(dir, &len, NULL) == NULL && len == 0);
        f = fopen(empty, "wb");
        assert(f != NULL);
        fclose(f);
        assert(chmod(empty, 0600) == 0);
        assert(pipecache_read_file(empty, &len, NULL) == NULL && len == 0);

        unlink(link);
        unlink(empty);
        unlink(good);
        rmdir(dir);
    }

    pthread_mutex_destroy(&dvk.slabLock);
    pthread_mutex_destroy(&dvk.retireLock);
    pthread_mutex_destroy(&dvk.renderPoolLock);
    pthread_mutex_destroy(&dvk.submitLock);
    pthread_mutex_destroy(&dvk.recordLock);
}

static struct {
    unsigned viewCount;
    VkImageView lastView;
    VkImageAspectFlags aspects[8];
    VkComponentMapping comps[8];
    unsigned bindPipeCalls, vpCalls, scCalls, bcCalls, srCalls, dbCalls, drawCalls;
    unsigned cullCalls, faceCalls, topoCalls, restartCalls, dtestCalls, dwriteCalls, dcmpCalls, stestCalls, sopCalls;
    VkImageView updatedSampleViews[8];
    unsigned updateSampleCount;
    VkImageView updatedInputViews[8];
    unsigned updateInputCount;
    VkImageView lastDepthFbView;
    unsigned pipeSeq;
} dsDedupMock;

static VkResult dedup_create_gp(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *a, VkPipeline *o) {
    (void)d; (void)c; (void)n; (void)info; (void)a;
    *o = (VkPipeline)(uintptr_t)(100u + ++dsDedupMock.pipeSeq);
    return VK_SUCCESS;
}

static VkResult ds_create_view(VkDevice d, const VkImageViewCreateInfo *info, const VkAllocationCallbacks *a, VkImageView *o) {
    (void)d; (void)a;
    const unsigned idx = dsDedupMock.viewCount++;
    VkImageView h = (VkImageView)(uintptr_t)(500 + idx);
    if (idx < 8) {
        dsDedupMock.aspects[idx] = info->subresourceRange.aspectMask;
        dsDedupMock.comps[idx] = info->components;
    }
    dsDedupMock.lastView = h;
    *o = h;
    return VK_SUCCESS;
}
static void ds_update_sets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c) {
    (void)d; (void)nc; (void)c;
    for (uint32_t i = 0; i < nw; i++) {
        if ((w[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) && w[i].pImageInfo && dsDedupMock.updateSampleCount < 8)
            dsDedupMock.updatedSampleViews[dsDedupMock.updateSampleCount++] = w[i].pImageInfo->imageView;
        if ((w[i].descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) && w[i].pImageInfo && dsDedupMock.updateInputCount < 8)
            dsDedupMock.updatedInputViews[dsDedupMock.updateInputCount++] = w[i].pImageInfo->imageView;
    }
}
static VkResult ds_create_fb(VkDevice d, const VkFramebufferCreateInfo *info, const VkAllocationCallbacks *a, VkFramebuffer *o) {
    (void)d; (void)a;
    if (info->attachmentCount > 0) dsDedupMock.lastDepthFbView = info->pAttachments[info->attachmentCount - 1];
    *o = (VkFramebuffer)(uintptr_t)777;
    return VK_SUCCESS;
}
static void dedup_bind_pipe(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { (void)cb; (void)bp; (void)p; dsDedupMock.bindPipeCalls++; }
static void dedup_vp(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkViewport *v) { (void)cb; (void)f; (void)c; (void)v; dsDedupMock.vpCalls++; }
static void dedup_sc(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkRect2D *r) { (void)cb; (void)f; (void)c; (void)r; dsDedupMock.scCalls++; }
static void dedup_bc(VkCommandBuffer cb, const float c[4]) { (void)cb; (void)c; dsDedupMock.bcCalls++; }
static void dedup_sr(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t r) { (void)cb; (void)f; (void)r; dsDedupMock.srCalls++; }
static void dedup_db(VkCommandBuffer cb, float c, float cl, float s) { (void)cb; (void)c; (void)cl; (void)s; dsDedupMock.dbCalls++; }
static void dedup_draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) { (void)cb; (void)vc; (void)ic; (void)fv; (void)fi; dsDedupMock.drawCalls++; }
static void dedup_cull(VkCommandBuffer cb, VkCullModeFlags m) { (void)cb; (void)m; dsDedupMock.cullCalls++; }
static void dedup_face(VkCommandBuffer cb, VkFrontFace f) { (void)cb; (void)f; dsDedupMock.faceCalls++; }
static void dedup_topo(VkCommandBuffer cb, VkPrimitiveTopology t) { (void)cb; (void)t; dsDedupMock.topoCalls++; }
static void dedup_restart(VkCommandBuffer cb, VkBool32 e) { (void)cb; (void)e; dsDedupMock.restartCalls++; }
static void dedup_dtest(VkCommandBuffer cb, VkBool32 e) { (void)cb; (void)e; dsDedupMock.dtestCalls++; }
static void dedup_dwrite(VkCommandBuffer cb, VkBool32 e) { (void)cb; (void)e; dsDedupMock.dwriteCalls++; }
static void dedup_dcmp(VkCommandBuffer cb, VkCompareOp op) { (void)cb; (void)op; dsDedupMock.dcmpCalls++; }
static void dedup_stest(VkCommandBuffer cb, VkBool32 e) { (void)cb; (void)e; dsDedupMock.stestCalls++; }
static void dedup_sop(VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp fa, VkStencilOp p, VkStencilOp df, VkCompareOp op) {
    (void)cb; (void)f; (void)fa; (void)p; (void)df; (void)op; dsDedupMock.sopCalls++;
}

static void init_dedup_render_vk(rn_vk *svk) {
    init_slab_mock_vk(svk);
    svk->CreateCommandPool = create_pool;
    svk->GetPhysicalDeviceFormatProperties = t1_format_props;
    svk->CreateImageView = ds_create_view;
    svk->DestroyImageView = t1_destroy_view;
    svk->CreateShaderModule = t1_create_shader;
    svk->DestroyShaderModule = t1_destroy_shader;
    svk->CreateDescriptorSetLayout = t1_create_dsl;
    svk->DestroyDescriptorSetLayout = t1_destroy_dsl;
    svk->CreatePipelineLayout = t1_create_pl;
    svk->DestroyPipelineLayout = t1_destroy_pl;
    svk->CreateRenderPass = t1_create_rp;
    svk->DestroyRenderPass = t1_destroy_rp;
    svk->CreateGraphicsPipelines = dedup_create_gp;
    svk->DestroyPipeline = t1_destroy_pipe;
    svk->CreateFramebuffer = ds_create_fb;
    svk->DestroyFramebuffer = t1_destroy_fb;
    svk->CreateDescriptorPool = t1_create_dp;
    svk->DestroyDescriptorPool = t1_destroy_dp;
    svk->ResetDescriptorPool = t1_reset_dp;
    svk->AllocateDescriptorSets = t1_alloc_ds;
    svk->UpdateDescriptorSets = ds_update_sets;
    svk->CmdBeginRenderPass = t1_noop_begin_rp;
    svk->CmdEndRenderPass = t1_noop_end_rp;
    svk->CmdBindPipeline = dedup_bind_pipe;
    svk->CmdBindDescriptorSets = t1_noop_bind_ds;
    svk->CmdSetViewport = dedup_vp;
    svk->CmdSetScissor = dedup_sc;
    svk->CmdSetBlendConstants = dedup_bc;
    svk->CmdSetStencilReference = dedup_sr;
    svk->CmdSetDepthBias = dedup_db;
    svk->CmdDraw = dedup_draw;
}

static void test_depth_swizzle_and_sampled_views(void) {
    memset(&dsDedupMock, 0, sizeof(dsDedupMock));
    rn_vk svk;
    init_dedup_render_vk(&svk);

    // 1. Non-identity swizzle on RN_VK_DEPTH32 and RN_VK_DEPTH32_STENCIL8 views must succeed.
    const unsigned swz[4] = {
        VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE
    };
    rn_vk_image d32Root = {.img = (VkImage)(uintptr_t)10, .view = (VkImageView)(uintptr_t)110, .format = RN_VK_DEPTH32,
        .fmt = VK_FORMAT_D32_SFLOAT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1};
    rn_vk_image dsRoot = {.img = (VkImage)(uintptr_t)11, .view = (VkImageView)(uintptr_t)111, .format = RN_VK_DEPTH32_STENCIL8,
        .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 8,
        .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1};
    rn_vk_image c0 = {.img = (VkImage)(uintptr_t)12, .view = (VkImageView)(uintptr_t)112, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};

    rn_vk_image *d32Swz = rn_vk_image_view_range(&svk, &d32Root, RN_VK_DEPTH32, swz, 0, 1, 0, 1, RN_IMAGE_2D);
    assert(d32Swz && d32Swz->hasSwizzle && dsDedupMock.viewCount == 1);
    assert(dsDedupMock.comps[0].r == VK_COMPONENT_SWIZZLE_R && dsDedupMock.comps[0].a == VK_COMPONENT_SWIZZLE_ONE);
    rn_vk_image *dsSwz = rn_vk_image_view_range(&svk, &dsRoot, RN_VK_DEPTH32_STENCIL8, swz, 0, 1, 0, 1, RN_IMAGE_2D);
    assert(dsSwz && dsSwz->hasSwizzle && dsDedupMock.viewCount == 2);

    // 2. Sampling combined DEPTH|STENCIL uses a DEPTH-only depthSampleView while preserving swizzle;
    // attaching a swizzled depth view as a framebuffer depth attachment creates an identity attachView.
    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_binding fbinds[1] = {{.binding = 32, .kind = RN_VK_SAMPLED_IMAGE, .count = 1}};
    rn_vk_render_desc rdesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .fbinds = fbinds, .nfbind = 1,
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .depth_stencil_format = RN_VK_DEPTH32,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp = rn_vk_render_create(&svk, &rdesc);
    assert(rp);
    rn_vk_arg farg = {.image = dsSwz};
    const rn_vk_target tg = {.image = &c0};
    const rn_vk_depth_target dt = {.image = d32Swz};
    const rn_vk_draw dr = {.pipe = rp, .fargs = &farg, .vertex_count = 3, .instance_count = 1};
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_ex(batch, &tg, 1, &dt, NULL, &dr, 1) == 0);
    assert(d32Swz->attachView != VK_NULL_HANDLE && dsDedupMock.lastDepthFbView == d32Swz->attachView);
    assert(dsSwz->depthSampleView != VK_NULL_HANDLE && dsDedupMock.updateSampleCount == 1);
    assert(dsDedupMock.updatedSampleViews[0] == dsSwz->depthSampleView);
    // Find the created views in dsDedupMock: attachView must have identity swizzle, depthSampleView DEPTH_BIT only with swz.
    const unsigned attIdx = (unsigned)((uintptr_t)d32Swz->attachView - 500u);
    const unsigned smpIdx = (unsigned)((uintptr_t)dsSwz->depthSampleView - 500u);
    assert(dsDedupMock.aspects[attIdx] == VK_IMAGE_ASPECT_DEPTH_BIT);
    assert(dsDedupMock.comps[attIdx].r == VK_COMPONENT_SWIZZLE_IDENTITY && dsDedupMock.comps[attIdx].a == VK_COMPONENT_SWIZZLE_IDENTITY);
    assert(dsDedupMock.aspects[smpIdx] == VK_IMAGE_ASPECT_DEPTH_BIT);
    assert(dsDedupMock.comps[smpIdx].r == VK_COMPONENT_SWIZZLE_R && dsDedupMock.comps[smpIdx].a == VK_COMPONENT_SWIZZLE_ONE);

    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, rp);
    rn_vk_image_destroy(&svk, d32Swz);
    rn_vk_image_destroy(&svk, dsSwz);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static void test_color_swizzle_render_target(void) {
    memset(&dsDedupMock, 0, sizeof(dsDedupMock));
    rn_vk svk;
    init_dedup_render_vk(&svk);

    const unsigned alphaSwz[4] = {
        VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R
    };
    rn_vk_image r8Root = {.img = (VkImage)(uintptr_t)20, .view = (VkImageView)(uintptr_t)120, .format = RN_VK_R8,
        .fmt = VK_FORMAT_R8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 32, .h = 32, .d = 1, .levels = 1, .layers = 1, .texel = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .storage = 1, .initialized = 1};

    rn_vk_image *r8Swz = rn_vk_image_view_range(&svk, &r8Root, RN_VK_R8, alphaSwz, 0, 1, 0, 1, RN_IMAGE_2D);
    assert(r8Swz && r8Swz->hasSwizzle && r8Swz->color && !r8Swz->storage);
    assert(dsDedupMock.comps[0].r == VK_COMPONENT_SWIZZLE_ZERO && dsDedupMock.comps[0].a == VK_COMPONENT_SWIZZLE_R);

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    svk.fetchInputLimit = 4;
    rn_vk_binding fbinds[1] = {{.binding = 0, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 0}};
    rn_vk_render_desc rdesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .fbinds = fbinds, .nfbind = 1,
        .ntargets = 1, .target_formats = {RN_VK_R8}, .topology = 3, .samples = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp = rn_vk_render_create(&svk, &rdesc);
    assert(rp);
    rn_vk_arg farg = {.image = r8Swz};
    const rn_vk_target tg = {.image = r8Swz};
    const rn_vk_draw dr = {.pipe = rp, .fargs = &farg, .vertex_count = 3, .instance_count = 1};
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, &dr, 1) == 0);
    assert(r8Swz->attachView != VK_NULL_HANDLE && dsDedupMock.lastDepthFbView == r8Swz->attachView);
    assert(dsDedupMock.updateInputCount == 1 && dsDedupMock.updatedInputViews[0] == r8Swz->attachView);
    const unsigned attIdx = (unsigned)((uintptr_t)r8Swz->attachView - 500u);
    assert(dsDedupMock.comps[attIdx].r == VK_COMPONENT_SWIZZLE_IDENTITY &&
           dsDedupMock.comps[attIdx].g == VK_COMPONENT_SWIZZLE_IDENTITY &&
           dsDedupMock.comps[attIdx].b == VK_COMPONENT_SWIZZLE_IDENTITY &&
           dsDedupMock.comps[attIdx].a == VK_COMPONENT_SWIZZLE_IDENTITY);

    rn_vk_image notColor = r8Root;
    notColor.color = 0;
    const rn_vk_target badTg = {.image = &notColor};
    svk.err[0] = '\0';
    assert(rn_vk_render_pass_ex(batch, &badTg, 1, NULL, NULL, &dr, 1) == 6);
    assert(strstr(rn_vk_last_error(&svk), "color target 0 rejected") != NULL);

    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, rp);
    rn_vk_image_destroy(&svk, r8Swz);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static size_t arena_req_bytes;
static uint64_t arena_mem_seq;
static void arena_buf_reqs(VkDevice d, VkBuffer b, VkMemoryRequirements *r) {
    (void)d; (void)b;
    r->size = arena_req_bytes ? arena_req_bytes : RN_VK_UPLOAD_ARENA_BYTES;
    r->alignment = 256;
    r->memoryTypeBits = 0x7;
}
static VkResult arena_create_buf(VkDevice d, const VkBufferCreateInfo *info, const VkAllocationCallbacks *a, VkBuffer *o) {
    (void)d; (void)a;
    arena_req_bytes = (size_t)info->size;
    slabMock.bufs++;
    *o = (VkBuffer)(uintptr_t)++arena_mem_seq;
    return VK_SUCCESS;
}
static VkResult arena_alloc_mem(VkDevice d, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *o) {
    (void)d; (void)a;
    slabMock.mems++;
    *o = (VkDeviceMemory)calloc(1, (size_t)info->allocationSize);
    return *o ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}
static void arena_free_mem(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)a;
    if (m) { slabMock.freedMems++; free((void *)m); }
}
static VkResult arena_map_mem(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void **p) {
    (void)d; (void)o; (void)s; (void)f;
    slabMock.maps++;
    *p = (void *)m;
    return VK_SUCCESS;
}

static VkDeviceAddress address_result;
static VkResult address_create_buf(VkDevice device, const VkBufferCreateInfo *info, const VkAllocationCallbacks *callbacks, VkBuffer *buffer) {
    assert(info->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
    return arena_create_buf(device, info, callbacks, buffer);
}
static VkResult address_alloc_mem(VkDevice device, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) {
    const VkMemoryAllocateFlagsInfo *flags = info->pNext;
    assert(flags && flags->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO);
    assert(flags->flags == VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT);
    return arena_alloc_mem(device, info, callbacks, memory);
}
static VkDeviceAddress address_query(VkDevice device, const VkBufferDeviceAddressInfo *info) {
    (void)device;
    assert(info->sType == VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO && info->buffer);
    return address_result;
}
static void test_addressable_buffers(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.CreateBuffer = address_create_buf;
    vk.GetBufferMemoryRequirements = arena_buf_reqs;
    vk.AllocateMemory = address_alloc_mem;
    vk.FreeMemory = arena_free_mem;
    vk.MapMemory = arena_map_mem;
    vk.GetBufferDeviceAddress = address_query;
    assert(!rn_vk_buffer_create_addressable(&vk, 256, 0));

    vk.bufferDeviceAddress = 1;
    address_result = UINT64_C(0x100008000);
    rn_vk_buffer *shared = rn_vk_buffer_create_addressable(&vk, 256, 0);
    assert(shared && rn_vk_buffer_address(shared) == address_result && rn_vk_buffer_contents(shared));
    assert(shared->noCache && !shared->needsZero);
    address_result += 256;
    rn_vk_buffer *local = rn_vk_buffer_create_addressable(&vk, 255, 1);
    assert(local && rn_vk_buffer_address(local) == address_result && !rn_vk_buffer_contents(local));
    assert(local->needsZero && rn_vk_buffer_is_private(local));
    assert(rn_vk_buffer_length(local) == 255 && arena_req_bytes == 256);
    assert(!rn_vk_buffer_create_addressable(&vk, SIZE_MAX, 1));
    rn_vk_buffer_destroy(&vk, shared);
    rn_vk_buffer_destroy(&vk, local);

    const unsigned freed = slabMock.freedMems;
    address_result = 0;
    assert(!rn_vk_buffer_create_addressable(&vk, 256, 0));
    assert(slabMock.freedMems == freed + 1 && !vk.unzeroedBuffers);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static void test_render_batch_upload_arena(void) {
    arena_req_bytes = 0; arena_mem_seq = 0;
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.slabInit = 0;
    svk.CreateBuffer = arena_create_buf;
    svk.GetBufferMemoryRequirements = arena_buf_reqs;
    svk.AllocateMemory = arena_alloc_mem;
    svk.FreeMemory = arena_free_mem;
    svk.MapMemory = arena_map_mem;

    rn_vk_render_batch *b = rn_vk_render_batch_begin(&svk);
    assert(b);
    uint8_t payload[128];
    for (unsigned i = 0; i < 84; i++) {
        memset(payload, (int)(i + 1), sizeof(payload));
        rn_vk_buffer *ubuf = NULL;
        uint64_t off = UINT64_MAX;
        assert(rn_vk_render_batch_upload(b, payload, sizeof(payload), 64, &ubuf, &off) == 1);
        assert(ubuf && ubuf == b->curArena && (off % 64) == 0);
        const uint8_t *mapped = (const uint8_t *)rn_vk_buffer_contents(ubuf) + off;
        assert(mapped[0] == (uint8_t)(i + 1) && mapped[sizeof(payload) - 1] == (uint8_t)(i + 1));
    }
    assert(b->arenaCount == 1);

    // Oversized (> 512 KiB) upload uses extraUploads cleanly.
    const size_t bigSize = RN_VK_UPLOAD_ARENA_BYTES + 4096;
    uint8_t *bigPayload = malloc(bigSize);
    assert(bigPayload);
    memset(bigPayload, 0x7b, bigSize);
    rn_vk_buffer *bigBuf = NULL;
    uint64_t bigOff = 999;
    assert(rn_vk_render_batch_upload(b, bigPayload, bigSize, 16, &bigBuf, &bigOff) == 1);
    assert(bigBuf && bigOff == 0 && b->extraUploadCount == 1);
    const uint8_t *bigMapped = (const uint8_t *)rn_vk_buffer_contents(bigBuf);
    assert(bigMapped[0] == 0x7b && bigMapped[bigSize - 1] == 0x7b);
    free(bigPayload);

    const unsigned memsAfterFirst = slabMock.mems;
    assert(rn_vk_render_batch_finish(b) == 0);
    assert(svk.uploadArenaPoolCount == 1);

    // Next batch reuses the pooled arena with zero new VkDeviceMemory allocations.
    rn_vk_render_batch *b2 = rn_vk_render_batch_begin(&svk);
    assert(b2);
    rn_vk_buffer *reuseBuf = NULL;
    uint64_t reuseOff = 1;
    memset(payload, 0x3c, sizeof(payload));
    assert(rn_vk_render_batch_upload(b2, payload, 32, 16, &reuseBuf, &reuseOff) == 1);
    assert(reuseBuf && reuseOff == 0 && slabMock.mems == memsAfterFirst);
    rn_vk_render_batch_abort(b2);
    assert(svk.uploadArenaPoolCount == 0);

    while (svk.uploadArenaPoolCount) {
        rn_vk_buffer *pooled = svk.uploadArenaPool[--svk.uploadArenaPoolCount];
        rn_vk_buffer_destroy(&svk, pooled);
    }
    assert(image_cache_purge(&svk) >= 0);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static void test_render_pass_state_dedup(void) {
    memset(&dsDedupMock, 0, sizeof(dsDedupMock));
    rn_vk dvk;
    init_dedup_render_vk(&dvk);
    dvk.eds = 1;
    dvk.eds2 = 1;
    dvk.dynamicRenderState = 1;
    dvk.dynamicPrimRestart = 1;
    dvk.CmdSetCullModeEXT = dedup_cull;
    dvk.CmdSetFrontFaceEXT = dedup_face;
    dvk.CmdSetPrimitiveTopologyEXT = dedup_topo;
    dvk.CmdSetPrimitiveRestartEnableEXT = dedup_restart;
    dvk.CmdSetDepthTestEnableEXT = dedup_dtest;
    dvk.CmdSetDepthWriteEnableEXT = dedup_dwrite;
    dvk.CmdSetDepthCompareOpEXT = dedup_dcmp;
    dvk.CmdSetStencilTestEnableEXT = dedup_stest;
    dvk.CmdSetStencilOpEXT = dedup_sop;
    dvk.CmdSetStencilCompareMask = dyn_set_scm;
    dvk.CmdSetStencilWriteMask = dyn_set_swm;

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc rdescA = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .dynamic_state = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rpA = rn_vk_render_create(&dvk, &rdescA);
    rdescA.blend[0].enabled = 1;
    rn_vk_render *rpB = rn_vk_render_create(&dvk, &rdescA);
    assert(rpA && rpB && rpA != rpB);

    rn_vk_image c0 = {.img = (VkImage)(uintptr_t)31, .view = (VkImageView)(uintptr_t)131, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    const rn_vk_target tg = {.image = &c0};
    rn_vk_draw draws[3] = {
        {.pipe = rpA, .vertex_count = 3, .instance_count = 1, .has_viewport = 1, .viewport = {0, 0, 16, 16, 0, 1},
         .has_scissor = 1, .scissor = {0, 0, 16, 16}, .has_dyn_state = 1, .dyn_topology = 3, .dyn_cull_mode = 2,
         .dyn_front_cw = 0, .dyn_depth = {.depth_compare = VK_COMPARE_OP_ALWAYS}},
        {.pipe = rpA, .vertex_count = 3, .instance_count = 1, .has_viewport = 1, .viewport = {0, 0, 16, 16, 0, 1},
         .has_scissor = 1, .scissor = {0, 0, 16, 16}, .has_dyn_state = 1, .dyn_topology = 3, .dyn_cull_mode = 2,
         .dyn_front_cw = 0, .dyn_depth = {.depth_compare = VK_COMPARE_OP_ALWAYS}},
        {.pipe = rpB, .vertex_count = 3, .instance_count = 1, .has_viewport = 1, .viewport = {0, 0, 16, 16, 0, 1},
         .has_scissor = 1, .scissor = {0, 0, 16, 16}, .has_dyn_state = 1, .dyn_topology = 4, .dyn_cull_mode = 1,
         .dyn_front_cw = 1, .dyn_depth = {.depth_compare = VK_COMPARE_OP_LESS, .depth_write = 1}},
    };

    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&dvk);
    assert(batch && rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws, 3) == 0);
    // Draw 1 matches Draw 0 completely -> skipped duplicate bindPipeline, viewport, scissor, cull, face, topo.
    assert(dsDedupMock.drawCalls == 3);
    assert(dsDedupMock.bindPipeCalls == 2);
    assert(dsDedupMock.vpCalls == 1 && dsDedupMock.scCalls == 1);
    assert(dsDedupMock.cullCalls == 2 && dsDedupMock.faceCalls == 2 && dsDedupMock.topoCalls == 2);

    // Second render pass in the same batch must reset cached pass state so draw 0 binds everything again.
    assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, &draws[0], 1) == 0);
    assert(dsDedupMock.drawCalls == 4);
    assert(dsDedupMock.bindPipeCalls == 3);
    assert(dsDedupMock.vpCalls == 2 && dsDedupMock.scCalls == 2);
    assert(dsDedupMock.cullCalls == 3 && dsDedupMock.faceCalls == 3 && dsDedupMock.topoCalls == 3);

    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&dvk, rpA);
    rn_vk_render_destroy(&dvk, rpB);
    pthread_mutex_destroy(&dvk.slabLock);
    pthread_mutex_destroy(&dvk.retireLock);
    pthread_mutex_destroy(&dvk.renderPoolLock);
    pthread_mutex_destroy(&dvk.submitLock);
    pthread_mutex_destroy(&dvk.recordLock);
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
    memset(slabMock.dummyMap, 0xca, 256);
    rn_vk_buffer *small = rn_vk_buffer_create_initialized(&svk, 64, NULL);
    assert(small && small->slab && !small->mem && slabMock.mems == 1 && slabMock.bufs == 1);
    assert(small->size == 64 && buffer_capacity(small) == 256 && rn_vk_buffer_length(small) == 64);
    for (size_t i = 0; i < 256; i++) assert(((uint8_t *)small->map)[i] == 0);
    memset(rn_vk_buffer_contents(small), 0xa5, buffer_capacity(small));
    rn_vk_buffer_destroy(&svk, small);
    assert(svk.bufCacheCount == 1 && svk.bufCacheBytes == 256);

    rn_vk_buffer *reused = rn_vk_buffer_create(&svk, 64);
    assert(reused == small && slabMock.mems == 1 && slabMock.bufs == 1 && svk.bufCacheCount == 0);
    const uint8_t *bytes = rn_vk_buffer_contents(reused);
    for (size_t i = 0; i < buffer_capacity(reused); i++) assert(bytes[i] == 0);
    // The same class recycled for another requested size: the logical size follows the request, the allocation stays, and the whole class is zeroed.
    memset(rn_vk_buffer_contents(reused), 0xa5, buffer_capacity(reused));
    rn_vk_buffer_destroy(&svk, reused);
    rn_vk_buffer *again = rn_vk_buffer_create(&svk, 72);
    assert(again == small && again->size == 72 && buffer_capacity(again) == 256 && slabMock.mems == 1 && svk.bufCacheBytes == 0);
    bytes = rn_vk_buffer_contents(again);
    for (size_t i = 0; i < 256; i++) assert(bytes[i] == 0);
    // A copy consumes exactly the supplied data. Scrub even the part
    // outside the logical length before another owner can see it.
    uint8_t initial[73];
    for (unsigned i = 0; i < sizeof(initial); i++) initial[i] = (uint8_t)(i + 1);
    memset(again->map, 0xa5, 256);
    rn_vk_buffer_destroy(&svk, again);
    rn_vk_buffer *copied = rn_vk_buffer_create_initialized(&svk, sizeof(initial), initial);
    assert(copied == small && copied->size == sizeof(initial) && !memcmp(copied->map, initial, sizeof(initial)));
    for (size_t i = sizeof(initial); i < 256; i++) assert(((uint8_t *)copied->map)[i] == 0);
    rn_vk_buffer_destroy(&svk, copied);
    // A different size class is not merged with it, and a zero length stays zero while the allocation is a class.
    rn_vk_buffer *zero = rn_vk_buffer_create(&svk, 0);
    assert(zero == small && zero->size == 0 && buffer_capacity(zero) == 256);
    rn_vk_buffer_destroy(&svk, zero);
    rn_vk_buffer *bigger = rn_vk_buffer_create(&svk, 300);
    assert(bigger && bigger != small && bigger->size == 300 && buffer_capacity(bigger) == 512 && svk.bufCacheCount == 1);
    rn_vk_buffer_destroy(&svk, bigger);
    assert(svk.bufCacheCount == 2 && svk.bufCacheBytes == 256 + 512);
    assert(buf_cache_purge(&svk) == 1);
    slabMock.freedMems = 0;

    // Non-power-of-two upload buffers reuse uploadCache via power-of-two size class.
    rn_vk_buffer *up = rn_vk_upload_acquire(&svk, 80);
    const unsigned memsBefore = slabMock.mems;
    assert(up && up->size == 80 && buffer_capacity(up) == 256);
    rn_vk_upload_release(&svk, up);
    rn_vk_buffer *upAgain = rn_vk_upload_acquire(&svk, 96);       // same class, other length: the logical size follows
    assert(upAgain == up && upAgain->size == 96 && buffer_capacity(upAgain) == 256 && slabMock.mems == memsBefore);
    rn_vk_upload_release(&svk, upAgain);

    assert(image_cache_purge(&svk) == 1);
    assert(svk.bufCacheCount == 0 && svk.bufCacheBytes == 0 && slabMock.freedMems == 1);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static void test_allocation_failure_paths(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.heapGranularity = 4096;

    // Ordinary host buffers: creation, allocation, bind and map failure all
    // return NULL, destroy any Vulkan buffer already made, and free any memory
    // allocation exactly once.
    slabMock.reqSize = RN_VK_BUF_SLAB_MAX + 4096;
    slabMock.reqAlign = 4096;
    slabMock.createBufFail = 1;
    assert(!rn_vk_buffer_create(&svk, slabMock.reqSize));
    assert(slabMock.bufs == 0 && slabMock.freedMems == 0);
    slabMock.createBufFail = 0;
    slabMock.allocFail = 1;
    assert(!rn_vk_buffer_create(&svk, slabMock.reqSize));
    assert(slabMock.bufs == 1 && slabMock.destroyedBufs == 1 && slabMock.freedMems == 0);
    slabMock.allocFail = 0;
    slabMock.bindBufFail = 1;
    assert(!rn_vk_buffer_create(&svk, slabMock.reqSize));
    assert(slabMock.bufs == 2 && slabMock.destroyedBufs == 2 && slabMock.freedMems == 1);
    slabMock.bindBufFail = 0;
    slabMock.mapFail = 1;
    assert(!rn_vk_buffer_create(&svk, slabMock.reqSize));
    assert(slabMock.bufs == 3 && slabMock.destroyedBufs == 3 && slabMock.freedMems == 2);
    slabMock.mapFail = 0;

    // Heap allocation and host mapping failures release the heap memory and do
    // not publish a half-created heap.
    slabMock.reqSize = 4096;
    slabMock.reqAlign = 4096;
    slabMock.allocFail = 1;
    assert(!rn_vk_heap_create(&svk, 16384, 0));
    slabMock.allocFail = 0;
    const unsigned freesBeforeMapFailure = slabMock.freedMems;
    slabMock.mapFail = 1;
    assert(!rn_vk_heap_create(&svk, 16384, 0));
    assert(slabMock.freedMems == freesBeforeMapFailure + 1);
    slabMock.mapFail = 0;

    rn_vk_heap *heap = rn_vk_heap_create(&svk, 16384, 0);
    assert(heap && rn_vk_heap_size(heap) == 16384 && rn_vk_heap_used(heap) == 0);
    assert(rn_vk_heap_available(heap, 4096) == 16384);

    // Placed buffer boundaries: exact fit at the end succeeds, one byte past
    // the end, misalignment and overlap fail without consuming capacity.
    rn_vk_buffer *first = rn_vk_heap_buffer_create(&svk, heap, 4096, UINT64_MAX);
    rn_vk_buffer *second = rn_vk_heap_buffer_create(&svk, heap, 4096, 4096);
    rn_vk_buffer *end = rn_vk_heap_buffer_create(&svk, heap, 4096, 12288);
    assert(first && second && end);
    assert(rn_vk_buffer_heap_offset(first) == 0 && rn_vk_buffer_heap_offset(second) == 4096 &&
           rn_vk_buffer_heap_offset(end) == 12288);
    assert(rn_vk_heap_used(heap) == 12288);
    assert(!rn_vk_heap_buffer_create(&svk, heap, 4096, 16384));
    assert(!rn_vk_heap_buffer_create(&svk, heap, 4096, 2048));   // below the required alignment
    assert(!rn_vk_heap_buffer_create(&svk, heap, 4096, 0));      // exact overlap
    assert(rn_vk_heap_used(heap) == 12288);

    // A bind failure after heap placement rolls the region back before the
    // failed buffer is destroyed.
    slabMock.bindBufFail = 1;
    assert(!rn_vk_heap_buffer_create(&svk, heap, 4096, 8192));
    assert(rn_vk_heap_used(heap) == 12288);
    slabMock.bindBufFail = 0;
    rn_vk_buffer *middle = rn_vk_heap_buffer_create(&svk, heap, 4096, 8192);
    assert(middle && rn_vk_heap_used(heap) == 16384 && rn_vk_heap_available(heap, 4096) == 0);

    // Destruction returns exactly the destroyed span and fragmented free space
    // is reported without merging across live placements.
    rn_vk_buffer_destroy(&svk, second);
    assert(rn_vk_heap_used(heap) == 12288 && rn_vk_heap_available(heap, 4096) == 4096);
    rn_vk_buffer_destroy(&svk, first);
    rn_vk_buffer_destroy(&svk, middle);
    rn_vk_buffer_destroy(&svk, end);
    assert(rn_vk_heap_used(heap) == 0 && rn_vk_heap_available(heap, 4096) == 16384);
    const unsigned freesBeforeHeapDestroy = slabMock.freedMems;
    rn_vk_heap_destroy(&svk, heap);
    assert(slabMock.freedMems == freesBeforeHeapDestroy + 1);
    assert(slabMock.bufs == slabMock.destroyedBufs);

    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static void test_import_mapping_failure_paths(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    svk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    svk.bridgeReadOnlyHostImport = mock_read_only_host_import;
    slabMock.reqSize = 4096;
    slabMock.reqAlign = 4096;
    rn_vk_image *surf = cached_surface(0, 16, 96);
    void *addr = (void *)(uintptr_t)0x100000;

    // A memory-allocation failure is transient: it must not turn into a
    // permanent "surface cannot be imported" refusal, and the next attempt can succeed.
    slabMock.allocFail = 1;
    assert(!rn_vk_image_host_import(&svk, surf, addr, 8192));
    assert(!rn_vk_image_host_import_refused(surf));
    slabMock.allocFail = 0;
    rn_vk_buffer *hostImport = rn_vk_image_host_import(&svk, surf, addr, 8192);
    assert(hostImport && !rn_vk_image_host_import_refused(surf));

    // A driver/kernel eligibility refusal is sticky only until the host binding
    // is invalidated (recycled IOSurfaceID, seed reset or surface teardown).
    rn_vk_image_invalidate_host_bindings(&svk, surf);
    hostPtrPropsFail = 1;
    assert(!rn_vk_image_host_import(&svk, surf, addr, 8192));
    assert(rn_vk_image_host_import_refused(surf));
    hostPtrPropsFail = 0;
    assert(!rn_vk_image_host_import(&svk, surf, addr, 8192));
    rn_vk_image_invalidate_host_bindings(&svk, surf);
    assert(rn_vk_image_host_import(&svk, surf, addr, 8192));
    rn_vk_image_invalidate_host_bindings(&svk, surf);

    // Shared-VRAM import caches 2 ping-pong slots for the same geometry, and failure/resize
    // is conservative: replacing with a different size or malforming the mapping drops
    // the previous backing and its generation instead of leaving stale GPU authority behind.
    const uint64_t tokA = (1ull << 62) | (17ull << 12);
    const uint64_t tokA2 = (1ull << 62) | (19ull << 12);
    const uint64_t tokB = (1ull << 62) | (18ull << 12);
    slabMock.allocFail = 1;
    assert(!rn_vk_image_shared_vram(&svk, surf, tokA, 4096));
    assert(!image_has_shared_vram(surf) && rn_vk_image_shared_vram_gen(surf) == 0);
    slabMock.allocFail = 0;
    rn_vk_buffer *shared0 = rn_vk_image_shared_vram(&svk, surf, tokA, 4096);
    rn_vk_buffer *shared0b = rn_vk_image_shared_vram(&svk, surf, tokA2, 4096);
    assert(shared0 && shared0b && shared0 != shared0b);
    // Double-buffered ping-pong hits both cached slots with zero re-imports.
    assert(rn_vk_image_shared_vram(&svk, surf, tokA, 4096) == shared0);
    assert(rn_vk_image_shared_vram(&svk, surf, tokA2, 4096) == shared0b);
    rn_vk_image_set_shared_vram_gen(surf, 99);
    const unsigned freesBeforeReplace = slabMock.freedMems;
    slabMock.allocFail = 1;
    assert(!rn_vk_image_shared_vram(&svk, surf, tokB, 8192));
    assert(!image_has_shared_vram(surf) && rn_vk_image_shared_vram_gen(surf) == 0);
    assert(slabMock.freedMems == freesBeforeReplace + 2);
    slabMock.allocFail = 0;
    rn_vk_buffer *shared1 = rn_vk_image_shared_vram(&svk, surf, tokB, 8192);
    assert(shared1);
    rn_vk_image_set_shared_vram_gen(surf, 100);
    const unsigned freesBeforeInvalid = slabMock.freedMems;
    assert(!rn_vk_image_shared_vram(&svk, surf, tokB, 8191));
    assert(!image_has_shared_vram(surf) && rn_vk_image_shared_vram_gen(surf) == 0);
    assert(slabMock.freedMems == freesBeforeInvalid + 1);
    rn_vk_buffer *shared2 = rn_vk_image_shared_vram(&svk, surf, tokB, 8192);
    assert(shared2);
    rn_vk_image_set_shared_vram_gen(surf, 101);

    // Seed-keyed producer export backoff: multiple render passes at the same seed
    // skip redundant RESERVE syscalls without advancing backoff; Frames 1..3 probe
    // immediately on seed change, then back off 2 -> 4 -> 8 frames and reset on accept.
    assert(rn_vk_image_shared_export_try_probe(surf, 10) == 1);
    rn_vk_image_shared_export_note_result(surf, 0, 10);
    // Passes 2..10 within Frame 1 (seed 10) skip without consuming Frame 2's probe!
    for (int i = 0; i < 9; i++) assert(rn_vk_image_shared_export_try_probe(surf, 10) == 0);
    assert(rn_vk_image_shared_export_try_probe(surf, 11) == 1); // immediate Frame 2 probe
    rn_vk_image_shared_export_note_result(surf, 0, 11);
    assert(rn_vk_image_shared_export_try_probe(surf, 12) == 1); // immediate Frame 3 probe
    rn_vk_image_shared_export_note_result(surf, 0, 12);
    // Miss #3 -> skip 2 distinct seeds (13, 14), probe on seed 15.
    assert(rn_vk_image_shared_export_try_probe(surf, 13) == 0);
    assert(rn_vk_image_shared_export_try_probe(surf, 13) == 0); // same seed doesn't decrement twice
    assert(rn_vk_image_shared_export_try_probe(surf, 14) == 0);
    assert(rn_vk_image_shared_export_try_probe(surf, 15) == 1);
    rn_vk_image_shared_export_note_result(surf, 1, 15);
    assert(rn_vk_image_shared_export_try_probe(surf, 15) == 1);

    // Consumer query throttle: first 3 distinct seeds probe immediately, duplicate
    // same-seed queries skip, CPU-only surfaces back off 3 -> 7 -> 15 seeds, and
    // once a surface hits shared VRAM (everHit), every new seed always queries.
    assert(rn_vk_image_shared_query_try_probe(surf, 1, 0) == 1);
    rn_vk_image_shared_query_note_result(surf, 0, 1);
    assert(rn_vk_image_shared_query_try_probe(surf, 1, 0) == 0); // duplicate same-seed skip
    assert(rn_vk_image_shared_query_try_probe(surf, 2, 0) == 1);
    rn_vk_image_shared_query_note_result(surf, 0, 2);
    assert(rn_vk_image_shared_query_try_probe(surf, 3, 0) == 1);
    rn_vk_image_shared_query_note_result(surf, 0, 3);
    // Miss #3 -> skip 3 distinct seeds (4, 5, 6), probe on seed 7 (and eager overrides skip).
    assert(rn_vk_image_shared_query_try_probe(surf, 4, 1) == 1);
    assert(rn_vk_image_shared_query_try_probe(surf, 4, 0) == 0);
    assert(rn_vk_image_shared_query_try_probe(surf, 4, 0) == 0);
    assert(rn_vk_image_shared_query_try_probe(surf, 5, 0) == 0);
    assert(rn_vk_image_shared_query_try_probe(surf, 6, 0) == 0);
    assert(rn_vk_image_shared_query_try_probe(surf, 7, 0) == 1);
    rn_vk_image_shared_query_note_result(surf, 1, 7);
    // After a hit, everHit is latched: consecutive misses never throttle new seeds!
    for (uint32_t s = 8; s < 16; s++) {
        assert(rn_vk_image_shared_query_try_probe(surf, s, 0) == 1);
        rn_vk_image_shared_query_note_result(surf, 0, s);
        assert(rn_vk_image_shared_query_try_probe(surf, s, 0) == 0);
    }

    // Per-device known shared-surface ring prevents sibling wrappers from skipping QUERY.
    assert(!rn_vk_shared_surface_is_known(&svk, 777u));
    rn_vk_shared_surface_note_known(&svk, 777u);
    assert(rn_vk_shared_surface_is_known(&svk, 777u));
    assert(!rn_vk_shared_surface_is_known(&svk, 778u));

    // Invalidating a cached surface resets query backoff so same-process readers re-probe.
    rn_vk_image *cachedReader = calloc(1, sizeof(*cachedReader));
    assert(cachedReader);
    cachedReader->surfId = 888u;
    cachedReader->surfPlane = 0u;
    cachedReader->sharedQuerySkip = 7u;
    cachedReader->sharedQueryMisses = 4u;
    cachedReader->sharedQueryHasMissSeed = 1u;
    cachedReader->sharedQueryLastMissSeed = 42u;
    svk.imageCache[0] = cachedReader;
    rn_vk_invalidate_cached_surface(&svk, 888u, 0u);
    assert(cachedReader->sharedQuerySkip == 0u && cachedReader->sharedQueryMisses == 0u &&
           cachedReader->sharedQueryHasMissSeed == 0u && cachedReader->sharedQueryLastMissSeed == 0u);
    svk.imageCache[0] = NULL;
    free(cachedReader);

    // Companion alt-format direct-sample binding reuses existing linear VkImage + sharedAltView.
    rn_vk_image srgbReader = {
        .w = 64, .h = 64, .d = 1, .levels = 1, .layers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .fmt = VK_FORMAT_B8G8R8A8_SRGB,
    };
    rn_vk_buffer companionVram = {
        .inVram = 1, .mem = (VkDeviceMemory)(uintptr_t)0x1234,
        .sharedImg = (VkImage)(uintptr_t)0x5678, .sharedView = (VkImageView)(uintptr_t)0x9abc,
        .sharedAltView = (VkImageView)(uintptr_t)0xdef0,
        .sharedImgFmt = VK_FORMAT_B8G8R8A8_UNORM, .sharedAltFmt = VK_FORMAT_B8G8R8A8_SRGB,
        .sharedImgW = 64, .sharedImgH = 64, .sharedImgTried = 1,
    };
    assert(rn_vk_image_try_bind_shared_direct(&svk, &srgbReader, &companionVram, 99u) == 1);
    assert(srgbReader.sharedDirectBuf == &companionVram && srgbReader.sharedDirectGen == 99u);
    assert(image_sampled_view(&svk, &srgbReader) == companionVram.sharedAltView);
    rn_vk_image_clear_shared_direct(&srgbReader);
    svk.identityDomainEnabled = 1;
    // A persistent heap descriptor must survive a change of shared VRAM generation.
    assert(!rn_vk_image_try_bind_shared_direct(&svk, &srgbReader, &companionVram, 100u));
    assert(!srgbReader.sharedDirectBuf);
    svk.identityDomainEnabled = 0;

    surf->allocationBytes = RN_VK_IMAGE_CACHE_BYTES + 4096;
    free(surf->stage);
    surf->stage = NULL;
    const unsigned freesBeforeDestroy = slabMock.freedMems;
    rn_vk_image_destroy(&svk, surf);
    assert(slabMock.freedMems == freesBeforeDestroy + 1);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static struct {
    size_t liveBytes;
    size_t capBytes;
    unsigned invalidHandleFails;
    VkDeviceSize sizes[64];
} hostImportBudgetMock;

static VkResult budget_alloc_mem(VkDevice dev, const VkMemoryAllocateInfo *info, const VkAllocationCallbacks *a, VkDeviceMemory *mem) {
    (void)dev; (void)a;
    if (hostImportBudgetMock.liveBytes + info->allocationSize > hostImportBudgetMock.capBytes) {
        hostImportBudgetMock.invalidHandleFails++;
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    const unsigned id = ++slabMock.mems;
    assert(id < 64);
    hostImportBudgetMock.sizes[id] = info->allocationSize;
    hostImportBudgetMock.liveBytes += info->allocationSize;
    *mem = (VkDeviceMemory)(uintptr_t)id;
    return VK_SUCCESS;
}

static void budget_free_mem(VkDevice dev, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    (void)dev; (void)a;
    const unsigned id = (unsigned)(uintptr_t)mem;
    if (id && id < 64 && hostImportBudgetMock.sizes[id]) {
        hostImportBudgetMock.liveBytes -= hostImportBudgetMock.sizes[id];
        hostImportBudgetMock.sizes[id] = 0;
    }
    slabMock.freedMems++;
}

static void test_host_import_budget_and_transient_retry(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    svk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    svk.bridgeReadOnlyHostImport = mock_read_only_host_import;
    svk.AllocateMemory = budget_alloc_mem;
    svk.FreeMemory = budget_free_mem;
    svk.mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    svk.cacheBytesLimit = 16u << 20;
    memset(&hostImportBudgetMock, 0, sizeof(hostImportBudgetMock));
    hostImportBudgetMock.capBytes = 12u << 20;

    // 1. VK_ERROR_INVALID_EXTERNAL_HANDLE on AllocateMemory (kernel userptr cap)
    //    is transient: it purges idle cached host bindings and succeeds on retry
    //    without latching hostImportRefused or hostWritebackRefused.
    slabMock.reqSize = 4096;
    slabMock.reqAlign = 4096;
    rn_vk_image *idleSurf = cached_surface(0, 16, 96);
    idleSurf->surfId = 101;
    int idleRefs = 0;
    rn_vk_image_bind_surface_owner(idleSurf, &idleRefs, 4096,
                                   retain_surface_test_owner, release_surface_test_owner);
    void *addrA = (void *)(uintptr_t)0x1000000;
    void *addrB = (void *)(uintptr_t)0x2000000;
    assert(rn_vk_image_host_writeback(&svk, idleSurf, addrA, 8u << 20));
    assert(hostImportBudgetMock.liveBytes == (8u << 20));
    rn_vk_image_destroy(&svk, idleSurf);
    assert(svk.imageCacheHostImportBytes == (8u << 20) && idleRefs == 1);

    rn_vk_image *liveSurf = cached_surface(0, 16, 96);
    liveSurf->surfId = 102;
    rn_vk_buffer *wb = rn_vk_image_host_writeback(&svk, liveSurf, addrB, 8u << 20);
    assert(wb && !rn_vk_image_host_writeback_refused(liveSurf));
    assert(hostImportBudgetMock.invalidHandleFails == 1);
    assert(svk.imageCacheHostImportBytes == 0 && idleRefs == 0);
    assert(hostImportBudgetMock.liveBytes == (8u << 20));

    // 2. Matching host_import reuses the existing RW hostWriteback buffer with zero extra BOs.
    const unsigned memsBeforeReuse = slabMock.mems;
    assert(rn_vk_image_host_import(&svk, liveSurf, addrB, 8u << 20) == wb);
    assert(slabMock.mems == memsBeforeReuse && hostImportBudgetMock.liveBytes == (8u << 20));

    // 3. Upgrading an existing read-only hostImport to RW hostWriteback releases the redundant RO BO.
    hostImportBudgetMock.capBytes = 64u << 20;
    rn_vk_image *upSurf = cached_surface(0, 16, 96);
    upSurf->surfId = 103;
    void *addrC = (void *)(uintptr_t)0x3000000;
    rn_vk_buffer *ro = rn_vk_image_host_import(&svk, upSurf, addrC, 4u << 20);
    assert(ro && hostImportBudgetMock.liveBytes == (12u << 20));
    rn_vk_buffer *rw = rn_vk_image_host_writeback(&svk, upSurf, addrC, 4u << 20);
    assert(rw && !upSurf->hostImport && hostImportBudgetMock.liveBytes == (12u << 20));

    // 4. LRU host-binding trimming on image cache park keeps idle pinned bytes <= limit
    //    and releases unnecessary surfaceOwner while keeping imageCacheBytes exact.
    svk.cacheBytesLimit = 10u << 20; // host-import cache limit follows min(64 MiB, cacheBytesLimit) = 10 MiB
    int liveRefs = 0;
    rn_vk_image_bind_surface_owner(liveSurf, &liveRefs, 4096,
                                   retain_surface_test_owner, release_surface_test_owner);
    rn_vk_image_destroy(&svk, liveSurf);
    assert(svk.imageCacheHostImportBytes == (8u << 20) && liveRefs == 1);
    rn_vk_image_destroy(&svk, upSurf); // 8 MiB + 4 MiB > 10 MiB -> trims older liveSurf (8 MiB), keeps upSurf (4 MiB)
    assert(svk.imageCacheHostImportBytes == (4u << 20));
    assert(liveRefs == 0 && !liveSurf->hostWriteback && upSurf->hostWriteback == rw);
    assert(image_cache_purge(&svk));
    assert(svk.imageCacheBytes == 0 && svk.imageCacheStageBytes == 0 && svk.imageCacheHostImportBytes == 0);
    assert(hostImportBudgetMock.liveBytes == 0);

    // 5. Bounded LRU transient purge frees oldest cold host bindings (>= 64 MiB)
    //    and preserves newer hot cached bindings instead of wiping the whole cache.
    svk.cacheBytesLimit = 128u << 20;
    hostImportBudgetMock.capBytes = 72u << 20;
    rn_vk_image *coldSurf = cached_surface(0, 16, 96);
    coldSurf->surfId = 104;
    rn_vk_image *hotSurf = cached_surface(0, 16, 96);
    hotSurf->surfId = 105;
    assert(rn_vk_image_host_writeback(&svk, coldSurf, (void *)(uintptr_t)0x4000000, 64u << 20));
    assert(rn_vk_image_host_writeback(&svk, hotSurf, (void *)(uintptr_t)0x8000000, 8u << 20));
    rn_vk_image_destroy(&svk, coldSurf);
    rn_vk_image_destroy(&svk, hotSurf);
    assert(svk.imageCacheHostImportBytes == (72u << 20));
    rn_vk_image *nextSurf = cached_surface(0, 16, 96);
    nextSurf->surfId = 106;
    assert(rn_vk_image_host_writeback(&svk, nextSurf, (void *)(uintptr_t)0x9000000, 4u << 20));
    assert(!coldSurf->hostWriteback && hotSurf->hostWriteback != NULL);
    assert(svk.imageCacheHostImportBytes == (8u << 20));
    rn_vk_image_destroy(&svk, nextSurf);
    assert(image_cache_purge(&svk));
    assert(svk.imageCacheBytes == 0 && svk.imageCacheStageBytes == 0 && svk.imageCacheHostImportBytes == 0);
    assert(hostImportBudgetMock.liveBytes == 0);

    // 6. Repeated global host-import exhaustion arms a transient backoff after
    //    RN_VK_HOST_IMPORT_BACKOFF_STREAK consecutive full-purge failures so callers
    //    do not storm RN_UC_BO_IMPORT_HOST on every frame, and rn_vk_import_host_buffer_rw_best
    //    does not double-call AllocateMemory on transient exhaustion.
    hostImportBudgetMock.capBytes = 4u << 20;
    hostImportBudgetMock.invalidHandleFails = 0;
    rn_vk_image *bigSurf = cached_surface(0, 16, 96);
    bigSurf->surfId = 107;
    for (unsigned i = 0; i < RN_VK_HOST_IMPORT_BACKOFF_STREAK; i++) {
        assert(!rn_vk_image_host_import(&svk, bigSurf, (void *)(uintptr_t)0xA000000, 8u << 20));
    }
    assert(hostImportBudgetMock.invalidHandleFails == (int)RN_VK_HOST_IMPORT_BACKOFF_STREAK);
    assert(!rn_vk_image_host_import_refused(bigSurf));
    // Backoff suppresses repeated kernel calls while the global cap stays full.
    assert(!rn_vk_image_host_import(&svk, bigSurf, (void *)(uintptr_t)0xA000000, 8u << 20));
    assert(!rn_vk_image_host_writeback(&svk, bigSurf, (void *)(uintptr_t)0xA000000, 8u << 20));
    assert(!rn_vk_import_host_buffer_rw_best(&svk, (void *)(uintptr_t)0xA000000, 8u << 20, 1));
    assert(hostImportBudgetMock.invalidHandleFails == (int)RN_VK_HOST_IMPORT_BACKOFF_STREAK);
    // Once backoff expires and budget is available, imports recover automatically.
    atomic_store_explicit(&svk.hostImportBackoffUntilNs, 0ull, memory_order_relaxed);
    hostImportBudgetMock.capBytes = 16u << 20;
    rn_vk_buffer *rwBest = rn_vk_import_host_buffer_rw_best(&svk, (void *)(uintptr_t)0xA000000, 8u << 20, 1);
    assert(rwBest && hostImportBudgetMock.liveBytes == (8u << 20));
    assert(atomic_load_explicit(&svk.hostImportTransientStreak, memory_order_relaxed) == 0u);
    rn_vk_buffer_destroy(&svk, rwBest);
    assert(hostImportBudgetMock.liveBytes == 0);
    rn_vk_image_destroy(&svk, bigSurf);
    assert(image_cache_purge(&svk));

    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static int test_dead_7101_only(uint32_t sid) { return sid != 7101u; }

static void test_dynamic_idle_reclaim(void) {
    unsetenv("RN_VK_SURFACE_RECYCLE");
    unsetenv("RN_VK_DISABLE_IMAGE_CACHE");
    configure_vk_env();
    rn_vk_set_surface_alive(NULL);

    memset(&hostImportBudgetMock, 0, sizeof(hostImportBudgetMock));
    hostImportBudgetMock.capBytes = 128u << 20;

    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    svk.slabInit = 0; // dedicated buffers so free counts are directly observable
    svk.cacheBytesLimit = 128u << 20;
    svk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    svk.bridgeReadOnlyHostImport = mock_read_only_host_import;
    svk.AllocateMemory = budget_alloc_mem;
    svk.FreeMemory = budget_free_mem;
    svk.mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    slabMock.reqSize = 4096;
    slabMock.reqAlign = 4096;

    // 1. Park a dead IOSurface (7101) and a live IOSurface (7102) with wired hostWriteback + stagePool buffer.
    rn_vk_image *deadSurf = cached_surface(0, 16, 96);
    deadSurf->surfId = 7101u;
    rn_vk_image *liveSurf = cached_surface(0, 16, 96);
    liveSurf->surfId = 7102u;
    int liveOwnerRefs = 0;
    rn_vk_image_bind_surface_owner(liveSurf, &liveOwnerRefs, 4096,
                                   retain_surface_test_owner, release_surface_test_owner);
    assert(rn_vk_image_host_writeback(&svk, liveSurf, (void *)(uintptr_t)0x5000000, 8u << 20));
    assert(hostImportBudgetMock.liveBytes == (8u << 20));

    rn_vk_image_destroy(&svk, deadSurf);
    rn_vk_image_destroy(&svk, liveSurf);
    assert(svk.imageCacheBytes > 0 && svk.imageCacheHostImportBytes == (8u << 20));

    const size_t stageBytes = RN_VK_BUF_SLAB_MAX + (128u << 10);
    slabMock.reqSize = stageBytes;
    slabMock.reqAlign = 4096;
    rn_vk_buffer *pooledStage = rn_vk_buffer_create(&svk, stageBytes);
    assert(pooledStage && stage_pool_put(&svk, pooledStage) == 1 && svk.stagePoolBytes == stageBytes);

    // Pin deterministic park timestamps so TTL transitions are exact.
    const uint64_t t0 = 1000000000000ULL;
    deadSurf->cacheParkNs = t0;
    liveSurf->cacheParkNs = t0;
    for (unsigned i = 0; i < RN_VK_STAGE_POOL_COUNT; i++) {
        if (svk.stagePool[i] == pooledStage) svk.stagePoolParkNs[i] = t0;
    }

    // 2. Dead IOSurface is immediately reaped via rolling alive probe at t0 + 1 s, while liveSurf remains warm.
    rn_vk_set_surface_alive(test_dead_7101_only);
    assert(rn_vk_reclaim_idle(&svk, t0 + 1000000000ULL,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0) == 1);
    assert(svk.imageCacheHostImportBytes == (8u << 20) && hostImportBudgetMock.liveBytes == (8u << 20) + stageBytes);
    assert(svk.stagePoolBytes == stageBytes && svk.imageCacheBytes > 0);

    // 3. At t0 + 16 s: wired hostWriteback is auto-detached back to the kernel, image & stagePool stay cached.
    assert(rn_vk_reclaim_idle(&svk, t0 + 16000000000ULL,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0) == 1);
    assert(svk.imageCacheHostImportBytes == 0 && hostImportBudgetMock.liveBytes == stageBytes && liveOwnerRefs == 0);
    assert(svk.imageCacheBytes > 0 && svk.stagePoolBytes == stageBytes);

    // 4. At t0 + 21 s: idle stagePool buffer expires back to the allocator.
    assert(rn_vk_reclaim_idle(&svk, t0 + 21000000000ULL,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0) == 1);
    assert(svk.stagePoolBytes == 0 && hostImportBudgetMock.liveBytes == 0 && svk.imageCacheBytes > 0);

    // 5. At t0 + 31 s: idle cached image + its staging buffer expire completely to 0.
    assert(rn_vk_reclaim_idle(&svk, t0 + 31000000000ULL,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 1) == 1);
    assert(svk.imageCacheBytes == 0 && svk.imageCacheStageBytes == 0 && svk.imageCacheHostImportBytes == 0);
    assert(svk.stagePoolBytes == 0 && hostImportBudgetMock.liveBytes == 0);

    // 6. GPU-authoritative (gpuSeedValid) and shared-VRAM / shared-direct cached images
    //    must NOT be discarded by idle TTL or critical-pressure (ttl=0) reclamation,
    //    while their idle host bindings still detach and non-authoritative images still expire.
    rn_vk_image *authImg = cached_surface(0, 16, 96);
    authImg->surfId = 7103u;
    authImg->initialized = 1;
    rn_vk_image_set_gpu_seed(authImg, 11u);
    int authOwnerRefs = 0;
    rn_vk_image_bind_surface_owner(authImg, &authOwnerRefs, 4096,
                                   retain_surface_test_owner, release_surface_test_owner);
    assert(rn_vk_image_host_writeback(&svk, authImg, (void *)(uintptr_t)0x6000000, 4u << 20));

    rn_vk_image *sharedImg = cached_surface(0, 16, 96);
    sharedImg->surfId = 7104u;
    rn_vk_buffer directBuf = {.sharedView = (VkImageView)(uintptr_t)0xbeef};
    sharedImg->sharedDirectBuf = &directBuf;
    sharedImg->sharedDirectGen = 77u;
    uint64_t gotGen = 0;
    assert(rn_vk_image_shared_direct_buf(sharedImg, &gotGen) == &directBuf && gotGen == 77u);
    rn_vk_image_set_shared_vram_gen(sharedImg, 77u);

    rn_vk_image *plainImg = cached_surface(0, 16, 96);
    plainImg->surfId = 7105u;

    rn_vk_image_destroy(&svk, authImg);
    rn_vk_image_destroy(&svk, sharedImg);
    rn_vk_image_destroy(&svk, plainImg);
    authImg->cacheParkNs = t0;
    sharedImg->cacheParkNs = t0;
    plainImg->cacheParkNs = t0;

    // Routine 31s sweep expires plainImg and detaches authImg's wired hostWriteback,
    // while keeping both authImg and sharedImg cached in VRAM.
    assert(rn_vk_reclaim_idle(&svk, t0 + 31000000000ULL,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0) == 1);
    assert(svk.imageCacheHostImportBytes == 0 && authOwnerRefs == 1);
    unsigned aliveAuth = 0;
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
        if (svk.imageCache[i] == authImg || svk.imageCache[i] == sharedImg) aliveAuth++;
        assert(svk.imageCache[i] != plainImg);
    }
    assert(aliveAuth == 2u);

    // Critical memory pressure (ttl=0, purgeAuxCaches=1) must still preserve authImg and sharedImg.
    rn_vk_reclaim_idle(&svk, t0 + 32000000000ULL, 0, 0, 0, 1);
    aliveAuth = 0;
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
        if (svk.imageCache[i] == authImg || svk.imageCache[i] == sharedImg) aliveAuth++;
    }
    assert(aliveAuth == 2u);
    rn_vk_image_clear_shared_direct(sharedImg);
    assert(rn_vk_image_shared_direct_buf(sharedImg, &gotGen) == NULL && gotGen == 0);
    // Teardown purge still reclaims everything cleanly.
    assert(image_cache_purge(&svk) >= 1 && svk.imageCacheBytes == 0 && authOwnerRefs == 0);

    // 7. Planar video surfaces (NV12/P010 Y/UV planes) with consumer sharedVram must count
    //    sharedVramBytes in imageCacheBytes and expire after hostImportTtlNs (4s), releasing
    //    both their shared VRAM BO and surfaceOwner CFRetain so video pools never leak.
    rn_vk_image *videoY = cached_surface(0, 16, 96);
    videoY->surfId = 7106u;
    videoY->format = RN_VK_R16;
    videoY->surfPlane = 0u;
    int videoRefs = 0;
    rn_vk_image_bind_surface_owner(videoY, &videoRefs, 4096,
                                   retain_surface_test_owner, release_surface_test_owner);
    videoY->sharedVram[0] = calloc(1, sizeof(*videoY->sharedVram[0]));
    assert(videoY->sharedVram[0]);
    videoY->sharedVram[0]->externalHost = 1;
    videoY->sharedVramBytes[0] = 16u << 20;
    videoY->sharedVramGen = 99u;
    rn_vk_image_destroy(&svk, videoY);
    assert(videoRefs == 1);
    assert(svk.imageCacheBytes >= (16u << 20));
    videoY->cacheParkNs = t0;
    assert(rn_vk_reclaim_idle(&svk, t0 + RN_VK_IDLE_HOST_IMPORT_TTL_NS + 1000000ULL,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0) == 1);
    assert(videoRefs == 0 && svk.imageCacheBytes == 0);

    // 8. CRITICAL VRAM pressure (purgeAuxCaches=2) trims duplicate sharedVram backup slots
    //    on surviving authoritative images while keeping the latest/direct slot and updating imageCacheBytes.
    rn_vk_image *dupImg = cached_surface(0, 16, 96);
    dupImg->surfId = 7107u;
    const size_t dupBaseBytes = dupImg->allocationBytes;
    dupImg->sharedVram[0] = calloc(1, sizeof(*dupImg->sharedVram[0]));
    dupImg->sharedVram[1] = calloc(1, sizeof(*dupImg->sharedVram[1]));
    assert(dupImg->sharedVram[0] && dupImg->sharedVram[1]);
    dupImg->sharedVram[0]->externalHost = 1;
    dupImg->sharedVram[1]->externalHost = 1;
    dupImg->sharedVramBytes[0] = 8u << 20;
    dupImg->sharedVramBytes[1] = 8u << 20;
    dupImg->sharedVramNext = 0; // slot 1 is newest (keep), slot 0 is backup (trim)
    dupImg->sharedVramGen = 42u;
    rn_vk_image_destroy(&svk, dupImg);
    assert(svk.imageCacheBytes == dupBaseBytes + (16u << 20));
    rn_vk_reclaim_idle(&svk, t0 + 1000ULL, 0, 0, 0, 2);
    assert(!dupImg->sharedVram[0] && dupImg->sharedVram[1] && svk.imageCacheBytes == dupBaseBytes + (8u << 20));
    assert(image_cache_purge(&svk) >= 1 && svk.imageCacheBytes == 0);

    rn_vk_set_surface_alive(NULL);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static int ownerOrderEvents[8];
static unsigned ownerOrderCount;
static void order_free_mem(VkDevice dev, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    if (ownerOrderCount < 8) ownerOrderEvents[ownerOrderCount++] = 1; // FreeMemory first
    budget_free_mem(dev, mem, a);
}
static void order_release_owner(const void *p) {
    if (ownerOrderCount < 8) ownerOrderEvents[ownerOrderCount++] = 2; // releaseSurfaceOwner strictly after
    release_surface_test_owner(p);
}

static void test_host_owner_unmap_after_free(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    svk.GetMemoryHostPointerPropertiesEXT = mock_host_ptr_props;
    svk.bridgeReadOnlyHostImport = mock_read_only_host_import;
    svk.AllocateMemory = budget_alloc_mem;
    svk.FreeMemory = order_free_mem;
    svk.mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    svk.cacheBytesLimit = 16u << 20;
    memset(&hostImportBudgetMock, 0, sizeof(hostImportBudgetMock));
    hostImportBudgetMock.capBytes = 64u << 20;
    ownerOrderCount = 0;

    // 1. Deferred detach while a frame is in flight must keep surfaceOwner alive until
    //    drain_retired runs vkFreeMemory, then release surfaceOwner strictly afterward.
    rn_vk_image *im1 = cached_surface(0, 16, 96);
    im1->surfId = 7201;
    int owner1 = 0;
    rn_vk_image_bind_surface_owner(im1, &owner1, 4096, retain_surface_test_owner, order_release_owner);
    assert(rn_vk_image_host_writeback(&svk, im1, (void *)(uintptr_t)0x4000000, 8u << 20));
    rn_vk_image_destroy(&svk, im1);
    assert(owner1 == 1 && hostImportBudgetMock.liveBytes == (8u << 20));

    // Simulate an in-flight GPU submission so rn_vk_buffer_destroy defers to retiredHead.
    svk.retireSubmitted = 1;
    svk.retireCompleted = 0;
    assert(rn_vk_reclaim_idle(&svk, im1->cacheParkNs + RN_VK_IDLE_HOST_IMPORT_TTL_NS + 1ULL,
                              RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS,
                              RN_VK_IDLE_STAGE_TTL_NS, 0) == 1);
    // While still in-flight, neither FreeMemory nor releaseSurfaceOwner may have run yet.
    assert(owner1 == 1 && hostImportBudgetMock.liveBytes == (8u << 20) && ownerOrderCount == 0);

    // Complete the submission and drain retired buffers: FreeMemory (1) MUST precede releaseSurfaceOwner (2).
    svk.retireCompleted = 1;
    drain_retired(&svk);
    assert(owner1 == 0 && hostImportBudgetMock.liveBytes == 0);
    assert(ownerOrderCount == 2 && ownerOrderEvents[0] == 1 && ownerOrderEvents[1] == 2);

    // 2. Evicting an image while a frame is in flight must also destroy its hostWriteback
    //    synchronously inside image_destroy_now before releasing surfaceOwner.
    ownerOrderCount = 0;
    rn_vk_image *im2 = cached_surface(0, 16, 96);
    im2->surfId = 7202;
    int owner2 = 0;
    rn_vk_image_bind_surface_owner(im2, &owner2, 4096, retain_surface_test_owner, order_release_owner);
    assert(rn_vk_image_host_writeback(&svk, im2, (void *)(uintptr_t)0x5000000, 8u << 20));
    svk.retireSubmitted = 2;
    svk.retireCompleted = 1;
    image_destroy_now(&svk, im2);
    assert(owner2 == 0 && hostImportBudgetMock.liveBytes == 0);
    assert(ownerOrderCount == 2 && ownerOrderEvents[0] == 1 && ownerOrderEvents[1] == 2);

    // The CPU ICD can decline a direct no-copy import. Exercise that exact
    // owner path with a mapped mock buffer small enough for the reuse pool.
    ownerOrderCount = 0;
    int caller = 1;
    rn_vk_buffer *host = rn_vk_import_host_buffer_rw(&svk, (void *)(uintptr_t)0x6000000, 65536);
    assert(host && host->externalHost && host->map == (void *)(uintptr_t)0x6000000);
    rn_vk_buffer_set_host_owner(host, &caller, order_release_owner);
    svk.retireCompleted = 2;
    svk.retireSubmitted = 3;
    rn_vk_buffer_destroy(&svk, host);
    drain_retired(&svk);
    assert(caller == 1 && !ownerOrderCount && hostImportBudgetMock.liveBytes == 65536);
    svk.retireCompleted = 3;
    drain_retired(&svk);
    assert(!caller && !hostImportBudgetMock.liveBytes);
    assert(ownerOrderCount == 2 && ownerOrderEvents[0] == 1 && ownerOrderEvents[1] == 2);

    // Clean up remaining parked im1 before tearing down svk.
    image_cache_purge(&svk);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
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
    pthread_mutex_destroy(&svk.recordLock);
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
    pthread_mutex_destroy(&svk.recordLock);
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

    slabMock.reqSize = RN_BIG_BUF_CACHE_MAX_BYTES + 4096;
    rn_vk_buffer *largeBuf = rn_vk_buffer_create(&vk, RN_BIG_BUF_CACHE_MAX_BYTES + 4096);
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
    pthread_mutex_destroy(&vk.recordLock);
}
#endif

static struct {
    unsigned allocCalls;
    unsigned resetCalls;
    unsigned freeCalls;
    unsigned allocSetTotal;
    unsigned allocSetCalls;
    unsigned updateCalls;
    unsigned bindDsCalls;
    unsigned bindDsSetsTotal;
    unsigned bindDsFirstSet[16];
    unsigned bindDsSetCount[16];
    unsigned bindVbCalls;
    unsigned bindIbCalls;
    VkBuffer boundIb;
    VkDeviceSize boundIbOffset;
    VkIndexType boundIbType;
    const rn_vk_draw *expectedIndexed;
    unsigned expectedCount, checkedCount;
    unsigned bindIndexRangeCalls;
    VkDeviceSize indexRanges[4];
    unsigned indexedIndirectCalls;
    unsigned viBarrierCalls;
    unsigned fbCreateCalls;
    unsigned fbDestroyCalls;
    unsigned fillCalls;
    uintptr_t nextCb;
    uintptr_t nextFb;
} batchOptMock;

static VkResult opt_alloc_cb(VkDevice d, const VkCommandBufferAllocateInfo *info, VkCommandBuffer *out) {
    (void)d;
    batchOptMock.allocCalls++;
    for (uint32_t i = 0; i < info->commandBufferCount; i++)
        out[i] = (VkCommandBuffer)(uintptr_t)(0x4000u + ++batchOptMock.nextCb);
    return VK_SUCCESS;
}
static VkResult opt_reset_cb(VkCommandBuffer cb, VkCommandBufferResetFlags flags) {
    (void)cb; (void)flags;
    batchOptMock.resetCalls++;
    return VK_SUCCESS;
}
static void opt_free_cb(VkDevice d, VkCommandPool pool, uint32_t count, const VkCommandBuffer *cbs) {
    (void)d; (void)pool; (void)cbs;
    batchOptMock.freeCalls += count;
}
static VkResult opt_alloc_ds(VkDevice d, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *out) {
    (void)d;
    batchOptMock.allocSetCalls++;
    batchOptMock.allocSetTotal += info->descriptorSetCount;
    for (uint32_t i = 0; i < info->descriptorSetCount; i++)
        out[i] = (VkDescriptorSet)(uintptr_t)(0x8000u + batchOptMock.allocSetTotal - info->descriptorSetCount + i + 1u);
    return VK_SUCCESS;
}
static void opt_update_ds(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c) {
    (void)d; (void)w; (void)nc; (void)c;
    batchOptMock.updateCalls += nw;
}
static void opt_bind_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl,
                        uint32_t firstSet, uint32_t setCount, const VkDescriptorSet *sets,
                        uint32_t dynCount, const uint32_t *dynOffs) {
    (void)cb; (void)bp; (void)pl; (void)sets; (void)dynCount; (void)dynOffs;
    if (batchOptMock.bindDsCalls < 16) {
        batchOptMock.bindDsFirstSet[batchOptMock.bindDsCalls] = firstSet;
        batchOptMock.bindDsSetCount[batchOptMock.bindDsCalls] = setCount;
    }
    batchOptMock.bindDsCalls++;
    batchOptMock.bindDsSetsTotal += setCount;
}
static void opt_bind_vb(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkBuffer *bufs, const VkDeviceSize *offs) {
    (void)cb; (void)first; (void)bufs; (void)offs;
    batchOptMock.bindVbCalls += count;
}
static void opt_draw_indexed(VkCommandBuffer cb, uint32_t ic, uint32_t inc, uint32_t fi, int32_t vo, uint32_t fin) {
    (void)cb;
    if (!batchOptMock.expectedIndexed) return;
    assert(batchOptMock.checkedCount < batchOptMock.expectedCount);
    const rn_vk_draw *dr = &batchOptMock.expectedIndexed[batchOptMock.checkedCount++];
    assert(batchOptMock.boundIb == dr->index_buffer->buf);
    assert(batchOptMock.boundIbType == (dr->index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16));
    assert(batchOptMock.boundIbOffset + (uint64_t)fi * (dr->index32 ? 4u : 2u) == dr->index_offset);
    assert(ic == dr->vertex_count && inc == (dr->instance_count ? dr->instance_count : 1));
    assert(vo == dr->base_vertex && fin == dr->first_instance);
}
static void opt_bind_ib(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkIndexType t) {
    (void)cb;
    batchOptMock.bindIbCalls++;
    batchOptMock.boundIb = buf;
    batchOptMock.boundIbOffset = off;
    batchOptMock.boundIbType = t;
}
static void opt_bind_index_range(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkDeviceSize size, VkIndexType type) {
    (void)cb; (void)buf;
    assert(off == 8 && type == VK_INDEX_TYPE_UINT16);
    assert(batchOptMock.bindIndexRangeCalls < 4);
    batchOptMock.indexRanges[batchOptMock.bindIndexRangeCalls++] = size;
}
static void opt_draw_indexed_indirect(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, uint32_t count, uint32_t stride) {
    (void)cb; (void)buf;
    assert(off == 16 && count == 1 && stride == sizeof(VkDrawIndexedIndirectCommand));
    batchOptMock.indexedIndirectCalls++;
}
static void opt_pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                                 VkDependencyFlags flags, uint32_t mc, const VkMemoryBarrier *mb,
                                 uint32_t bc, const VkBufferMemoryBarrier *bb,
                                 uint32_t ic, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)flags; (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
    if (src == VK_PIPELINE_STAGE_VERTEX_INPUT_BIT && dst == VK_PIPELINE_STAGE_VERTEX_INPUT_BIT)
        batchOptMock.viBarrierCalls++;
}
static VkResult opt_create_fb(VkDevice d, const VkFramebufferCreateInfo *info, const VkAllocationCallbacks *a, VkFramebuffer *o) {
    (void)d; (void)info; (void)a;
    batchOptMock.fbCreateCalls++;
    *o = (VkFramebuffer)(uintptr_t)(0x9000u + ++batchOptMock.nextFb);
    return VK_SUCCESS;
}
static void opt_destroy_fb(VkDevice d, VkFramebuffer fb, const VkAllocationCallbacks *a) {
    (void)d; (void)fb; (void)a;
    batchOptMock.fbDestroyCalls++;
}
static void opt_fill_buffer(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t data) {
    (void)cb; (void)dst; (void)off; (void)size; (void)data;
    batchOptMock.fillCalls++;
}

static void init_opt_mock_vk(rn_vk *vk) {
    init_dedup_render_vk(vk);
    vk->uniformAlign = 16;
    vk->CreateFence = create_fence;
    vk->DestroyFence = destroy_fence;
    vk->ResetFences = reset_fence;
    vk->QueueSubmit = submit;
    vk->WaitForFences = wait_fence;
    vk->AllocateCommandBuffers = opt_alloc_cb;
    vk->ResetCommandBuffer = opt_reset_cb;
    vk->BeginCommandBuffer = begin_buffer;
    vk->EndCommandBuffer = end_buffer;
    vk->FreeCommandBuffers = opt_free_cb;
    vk->AllocateDescriptorSets = opt_alloc_ds;
    vk->UpdateDescriptorSets = opt_update_ds;
    vk->CmdBindDescriptorSets = opt_bind_ds;
    vk->CmdBindVertexBuffers = opt_bind_vb;
    vk->CmdBindIndexBuffer = opt_bind_ib;
    vk->CmdDrawIndexed = opt_draw_indexed;
    vk->CmdPipelineBarrier = opt_pipeline_barrier;
    vk->CreateFramebuffer = opt_create_fb;
    vk->DestroyFramebuffer = opt_destroy_fb;
    vk->CmdFillBuffer = opt_fill_buffer;
}

static void test_indexed_draw_bindings(void) {
    memset(&batchOptMock, 0, sizeof(batchOptMock));
    memset(&dsDedupMock, 0, sizeof(dsDedupMock));
    rn_vk vk;
    init_opt_mock_vk(&vk);
    const uint32_t dummySpv[] = {0x07230203u, 0x00010000u, 0, 1, 0};
    const rn_vk_render_desc desc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .blend = {{.write_mask = 15}},
    };
    rn_vk_render *pipeline = rn_vk_render_create(&vk, &desc);
    assert(pipeline);
    rn_vk_image color = {.img = (VkImage)(uintptr_t)703, .view = (VkImageView)(uintptr_t)704, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 8, .h = 8, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1};
    const rn_vk_target target = {.image = &color};
    rn_vk_buffer indices = {.buf = (VkBuffer)(uintptr_t)705, .size = 64};
    rn_vk_buffer args = {.buf = (VkBuffer)(uintptr_t)706, .size = 64};
    rn_vk_draw draw = {.pipe = pipeline, .index_buffer = &indices, .index_offset = 8, .index_length = 6,
        .indirect_buffer = &args, .indirect_offset = 16, .requires_indirect_first_instance = 1};
    vk.CmdDrawIndexedIndirect = opt_draw_indexed_indirect;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch && rn_vk_render_pass(batch, &target, 1, &draw, 1) == 4);
    rn_vk_render_batch_abort(batch);

    vk.CmdBindIndexBuffer2KHR = opt_bind_index_range;
    vk.robustBufferAccess2 = 1;
    batch = rn_vk_render_batch_begin(&vk);
    assert(batch && rn_vk_render_pass(batch, &target, 1, &draw, 1) == 4);
    rn_vk_render_batch_abort(batch);
    assert(!batchOptMock.indexedIndirectCalls);

    vk.indirectFirstInstance = 1;
    rn_vk_draw draws[] = {draw, draw, draw, draw, draw};
    draws[2].index_length = 10;
    draws[3].index_length = 0;
    draws[4].index_length = 58;  // offset 8 leaves 56 bytes
    batch = rn_vk_render_batch_begin(&vk);
    assert(batch && rn_vk_render_pass(batch, &target, 1, &draws[4], 1) == 4);
    assert(!batchOptMock.indexedIndirectCalls);
    assert(rn_vk_render_pass(batch, &target, 1, draws, 4) == 0);
    assert(batchOptMock.bindIndexRangeCalls == 2 && batchOptMock.indexRanges[0] == 6 && batchOptMock.indexRanges[1] == 10);
    assert(batchOptMock.bindIbCalls == 1 && batchOptMock.indexedIndirectCalls == 4);

    // Consecutive triangles share one binding per index type. The final
    // triangle ends exactly at the logical end of the buffer.
    enum { triangles = 128 };
    rn_vk_draw *stream = calloc(triangles, sizeof(*stream));
    assert(stream);
    batchOptMock.expectedIndexed = stream;
    for (unsigned wide = 0; wide < 2; wide++) {
        const unsigned stride = wide ? 12u : 6u;
        indices.size = 12u + triangles * stride;
        for (unsigned i = 0; i < triangles; i++)
            stream[i] = (rn_vk_draw){.pipe = pipeline, .index_buffer = &indices, .index32 = wide,
                .index_offset = 12u + i * stride, .vertex_count = 3, .base_vertex = (int32_t)i - 8,
                .instance_count = i % 4, .first_instance = i};
        batchOptMock.expectedCount = triangles;
        batchOptMock.checkedCount = batchOptMock.bindIbCalls = 0;
        assert(!rn_vk_render_pass(batch, &target, 1, stream, triangles));
        assert(batchOptMock.checkedCount == triangles && batchOptMock.bindIbCalls == 1);
        printf("uint%u index stream: %u binds for %u direct draws\n", wide ? 32u : 16u,
               batchOptMock.bindIbCalls, batchOptMock.checkedCount);
    }

    // Backward offset, restart, type change, buffer change and a truncated
    // robust-access read each require a fresh binding at the requested byte.
    rn_vk_buffer other = {.buf = (VkBuffer)(uintptr_t)707, .size = 64};
    stream[1].index_offset = 8;
    stream[2].barrier_before = 1;
    stream[3].index32 = 0;
    stream[4].index32 = 0;
    stream[4].index_buffer = &other;
    stream[4].index_offset = 4;
    stream[5] = stream[4];
    stream[5].index_offset = 60;
    stream[6] = draw;
    stream[6].index_length = 0;
    stream[6].index_buffer = &other;
    stream[6].index_offset = 62;
    batchOptMock.checkedCount = batchOptMock.bindIbCalls = 0;
    batchOptMock.expectedCount = 6;
    assert(!rn_vk_render_pass(batch, &target, 1, stream, 7));
    assert(batchOptMock.checkedCount == 6 && batchOptMock.bindIbCalls == 7);
    assert(batchOptMock.indexedIndirectCalls == 5 && batchOptMock.boundIbOffset == 62);
    batchOptMock.expectedIndexed = NULL;
    free(stream);

    rn_vk_draw edge = {.index_buffer = &indices, .vertex_count = 3, .index_offset = 4, .index32 = 1};
    assert(!rn_draw_first_index(&edge, 2));    // misaligned binding
    edge.index_offset = 6;
    assert(!rn_draw_first_index(&edge, 0));    // misaligned slice
    edge.index_offset = 8;
    edge.index_length = 12;
    assert(!rn_draw_first_index(&edge, 0));    // bounded direct draw
    edge.index_length = 0;
    indices.size = SIZE_MAX;
    edge.index_offset = ((uint64_t)UINT32_MAX - 2) * 4;
    assert(!rn_draw_first_index(&edge, 0));    // firstIndex + count would wrap
    edge.index_offset = ((uint64_t)UINT32_MAX + 2) * 4;
    assert(!rn_draw_first_index(&edge, 0));    // firstIndex itself would wrap
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&vk, pipeline);
    fb_cache_clear(&vk);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static void test_reusable_command_buffer(void) {
    memset(&batchOptMock, 0, sizeof(batchOptMock));
    gpu.timeout = 0;
    gpu.reject = 0;
    gpu.recovery_result = VK_SUCCESS;
    rn_vk vk;
    init_opt_mock_vk(&vk);

    // 1. Sync command buffer checked out/in and reset on reuse without FreeCommandBuffers.
    rn_vk_render_batch *b1 = rn_vk_render_batch_begin(&vk);
    assert(b1 && b1->cb && b1->cbCached);
    assert(batchOptMock.allocCalls == 1 && batchOptMock.resetCalls == 0 && !vk.syncCb);
    rn_vk_render_batch_abort(b1);
    assert(vk.syncCb && batchOptMock.freeCalls == 0);

    rn_vk_render_batch *b2 = rn_vk_render_batch_begin(&vk);
    assert(b2 && b2->cb && batchOptMock.allocCalls == 1 && batchOptMock.resetCalls == 1 && !vk.syncCb);
    rn_vk_render_batch_abort(b2);
    assert(vk.syncCb && batchOptMock.freeCalls == 0);

    // 2. Async frame slot command buffer reuse across frames.
    rn_vk_render_batch *a1 = rn_vk_render_batch_begin_async(&vk);
    assert(a1 && a1->slot == 1 && batchOptMock.allocCalls == 2);
    a1->count = 1;
    a1->passes[0].descriptors.handle = (VkDescriptorPool)(uintptr_t)0x55;
    assert(!rn_vk_render_batch_submit(a1));
    signal_fence((unsigned)(uintptr_t)a1->fence);
    assert(!rn_vk_render_batch_retire(a1));
    assert(vk.frameCbs[0] && batchOptMock.freeCalls == 0);

    rn_vk_render_batch *a2 = rn_vk_render_batch_begin_async(&vk);
    assert(a2 && a2->slot == 1 && batchOptMock.allocCalls == 2 && batchOptMock.resetCalls == 2 && !vk.frameCbs[0]);
    rn_vk_render_batch_abort(a2);
    assert(vk.frameCbs[0] && batchOptMock.freeCalls == 0);

    // 3. Unconfirmed timeout or deviceFailed must NOT return the CB to cache.
    vk.deviceFailed = 0;
    rn_vk_render_batch *b3 = rn_vk_render_batch_begin(&vk);
    assert(b3 && !vk.syncCb);
    vk.deviceFailed = 1;
    rn_vk_render_batch_abort(b3);
    assert(!vk.syncCb && batchOptMock.freeCalls == 1);

    fb_cache_clear(&vk);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static void test_render_pass_descriptor_and_bind_dedup(void) {
    memset(&batchOptMock, 0, sizeof(batchOptMock));
    memset(&dsDedupMock, 0, sizeof(dsDedupMock));
    gpu.timeout = 0;
    gpu.reject = 0;
    rn_vk vk;
    init_opt_mock_vk(&vk);

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    const rn_vk_binding vbinds[1] = {{.binding = 0, .kind = RN_VK_UNIFORM_BUFFER, .count = 1}};
    const rn_vk_binding fbinds[1] = {{.binding = 0, .kind = RN_VK_SAMPLED_IMAGE, .count = 1}};
    const rn_vk_vattr vattrs[1] = {{0, 0, VK_FORMAT_R32G32_SFLOAT, 0}};
    const rn_vk_vlayout vlayouts[1] = {{.binding = 0, .stride = 16}};
    rn_vk_render_desc desc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .vbinds = vbinds, .nvbind = 1, .fbinds = fbinds, .nfbind = 1,
        .vattrs = vattrs, .nvattr = 1, .vlayouts = vlayouts, .nvlayout = 1,
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp = rn_vk_render_create(&vk, &desc);
    assert(rp && rp->hasImageBind && rp->stageArgCount[0] == 1 && rp->stageArgCount[1] == 1);

    rn_vk_render_desc emptyDesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rpEmpty = rn_vk_render_create(&vk, &emptyDesc);
    assert(rpEmpty && !rpEmpty->hasImageBind && rpEmpty->stageArgCount[0] == 0 && rpEmpty->stageArgCount[1] == 0);

    rn_vk_image rt = {.img = (VkImage)(uintptr_t)101, .view = (VkImageView)(uintptr_t)201, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    rn_vk_image tex0 = {.img = (VkImage)(uintptr_t)102, .view = (VkImageView)(uintptr_t)202, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    rn_vk_image tex1 = {.img = (VkImage)(uintptr_t)103, .view = (VkImageView)(uintptr_t)203, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    rn_vk_buffer ubuf = {.buf = (VkBuffer)(uintptr_t)0x501, .size = 256};
    rn_vk_buffer vbuf = {.buf = (VkBuffer)(uintptr_t)0x502, .size = 1024};
    rn_vk_buffer ibuf = {.buf = (VkBuffer)(uintptr_t)0x503, .size = 1024};
    rn_vk_vbuf vbufs[RN_VK_MAX_VERTEX_BINDINGS] = {{0}};
    vbufs[0] = (rn_vk_vbuf){&vbuf, 64};

    rn_vk_arg vargs0[1] = {{.buffer = &ubuf, .offset = 0}};
    rn_vk_arg fargs0[1] = {{.image = &tex0}};
    rn_vk_arg fargs1[1] = {{.image = &tex1}};
    rn_vk_draw draws[4] = {
        {.pipe = rp, .vargs = vargs0, .fargs = fargs0, .vbufs = vbufs, .index_buffer = &ibuf, .index_offset = 0, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp, .vargs = vargs0, .fargs = fargs0, .vbufs = vbufs, .index_buffer = &ibuf, .index_offset = 0, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp, .vargs = vargs0, .fargs = fargs1, .vbufs = vbufs, .index_buffer = &ibuf, .index_offset = 0, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp, .vargs = vargs0, .fargs = fargs1, .vbufs = vbufs, .index_buffer = &ibuf, .index_offset = 0, .vertex_count = 3, .instance_count = 1, .barrier_before = 1},
    };
    const rn_vk_target tg = {.image = &rt};

    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch && rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws, 4) == 0);
    // Draws: 0 allocates V+F (2 sets), 1 reuses V+F (0), 2 reuses V + allocates F (1), 3 reuses V+F (0) => 3 sets total (not 8).
    assert(batchOptMock.allocSetTotal == 3 && batchOptMock.updateCalls == 3);
    // Descriptor binds: draw 0 binds 2 (sets 0..1); draw 1 skipped; draw 2 binds 1 (set 1); draw 3 restarts & rebinds 2 (sets 0..1).
    assert(batchOptMock.bindDsCalls == 3 && batchOptMock.bindDsSetsTotal == 5);
    assert(batchOptMock.bindDsFirstSet[1] == 1 && batchOptMock.bindDsSetCount[1] == 1);
    assert(batchOptMock.bindDsFirstSet[2] == 0 && batchOptMock.bindDsSetCount[2] == 2);
    // Vertex and index buffer bound only on draw 0 and draw 3 (after barrier_before restart).
    assert(batchOptMock.bindVbCalls == 2 && batchOptMock.bindIbCalls == 2);
    // RN_VK_DRAWSYNC fires for draw 1 and 2, suppressed for restarted draw 3.
    assert(batchOptMock.viBarrierCalls == 2);

    // A ring of static, page-aligned uniform ranges revisited within one pass.
    // Count actual Vulkan descriptor writes, not hash values or wall-clock time.
    enum { ranges = 32, drawCount = ranges * 8 };
    rn_vk_draw *ring = calloc(drawCount, sizeof(*ring));
    assert(ring);
    rn_vk_arg offsets[ranges];
    ubuf.size = ranges * 4096;
    for (unsigned i = 0; i < ranges; i++)
        offsets[i] = (rn_vk_arg){.buffer = &ubuf, .offset = i * 4096u};
    for (unsigned i = 0; i < drawCount; i++) {
        ring[i] = draws[0];
        ring[i].vargs = &offsets[i % ranges];
    }
    batchOptMock.updateCalls = 0;
    assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, ring, drawCount) == 0);
    printf("aligned descriptor ring: %u writes for %d draws\n", batchOptMock.updateCalls, drawCount);
    // The bounded probe chain may occasionally evict a valid entry under ASLR.
    assert(batchOptMock.updateCalls >= ranges + 1 && batchOptMock.updateCalls < 2 * ranges);
    printf("aligned descriptor ring: %zu descriptor scratch slots for %d draws\n", vk.passWriteCap, drawCount);
    assert(vk.passWriteCap < drawCount);
    free(ring);

    // Second pass with 3 draws of empty descriptor sets must allocate only 1 shared empty set total.
    batchOptMock.allocSetTotal = 0;
    batchOptMock.updateCalls = 0;
    batchOptMock.bindDsCalls = 0;
    rn_vk_draw emptyDraws[3] = {
        {.pipe = rpEmpty, .vertex_count = 3, .instance_count = 1},
        {.pipe = rpEmpty, .vertex_count = 3, .instance_count = 1},
        {.pipe = rpEmpty, .vertex_count = 3, .instance_count = 1},
    };
    assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, emptyDraws, 3) == 0);
    assert(batchOptMock.allocSetTotal == 1 && batchOptMock.updateCalls == 0 && batchOptMock.bindDsCalls == 1);

    // Lazy descCache flush + return-to-A dedup: A, A, B, A must still allocate only 3 sets (1 V + 2 F).
    batchOptMock.allocSetTotal = 0;
    batchOptMock.updateCalls = 0;
    batchOptMock.bindDsCalls = 0;
    batchOptMock.bindVbCalls = 0;
    rn_vk_draw abaDraws[4] = {draws[0], draws[1], draws[2], draws[0]};
    assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, abaDraws, 4) == 0);
    assert(batchOptMock.allocSetTotal == 3 && batchOptMock.updateCalls == 3);
    // Draw 0 binds V+F, draw 1 skipped, draw 2 binds F(tex1), draw 3 binds F(tex0); no pass restart.
    assert(batchOptMock.bindDsCalls == 3 && batchOptMock.bindVbCalls == 1);

    // Target-sampling feedback on a later draw must still trigger passHasFeedback and split the pass.
    rn_vk_arg fargsFeedback[1] = {{.image = &rt}};
    rn_vk_draw fbDraws[2] = {draws[0], draws[0]};
    fbDraws[1].fargs = fargsFeedback;
    batchOptMock.bindDsCalls = 0;
    batchOptMock.bindVbCalls = 0;
    assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, fbDraws, 2) == 0);
    assert(batchOptMock.bindVbCalls == 2 && batchOptMock.bindDsCalls == 2);

    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&vk, rp);
    rn_vk_render_destroy(&vk, rpEmpty);
    fb_cache_clear(&vk);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static void test_multi_attachment_fb_cache_and_unzeroed_fast_path(void) {
    memset(&batchOptMock, 0, sizeof(batchOptMock));
    gpu.timeout = 0;
    gpu.reject = 0;
    rn_vk vk;
    init_opt_mock_vk(&vk);

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc desc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .depth_stencil_format = RN_VK_DEPTH32,
        .topology = 3, .samples = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp = rn_vk_render_create(&vk, &desc);
    assert(rp);
    rn_vk_image rt = {.img = (VkImage)(uintptr_t)301, .view = (VkImageView)(uintptr_t)401, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1};
    rn_vk_image depthImg = {.img = (VkImage)(uintptr_t)302, .view = (VkImageView)(uintptr_t)402, .format = RN_VK_DEPTH32,
        .fmt = VK_FORMAT_D32_SFLOAT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1};
    const rn_vk_target tg = {.image = &rt};
    const rn_vk_depth_target dt = {.image = &depthImg};
    rn_vk_buffer ibuf = {.buf = (VkBuffer)(uintptr_t)0x601, .size = 256};
    rn_vk_draw draw = {.pipe = rp, .index_buffer = &ibuf, .vertex_count = 3, .instance_count = 1};

    // Pass 1 misses fbCache -> creates 1 framebuffer and caches it. unzeroedBuffers == 0 -> no CmdFillBuffer.
    rn_vk_render_batch *b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tg, 1, &dt, NULL, &draw, 1) == 0);
    assert(batchOptMock.fbCreateCalls == 1 && b->passes[0].framebuffer == VK_NULL_HANDLE && !batchOptMock.fillCalls);
    rn_vk_render_batch_abort(b);

    // Pass 2 hits fbCache -> 0 new framebuffers. Also verify unzeroedBuffers > 0 triggers lazy clear once.
    mark_buffer_needs_zero(&vk, &ibuf);
    assert(vk.unzeroedBuffers == 1);
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tg, 1, &dt, NULL, &draw, 1) == 0);
    assert(batchOptMock.fbCreateCalls == 1 && batchOptMock.fillCalls == 1 && vk.unzeroedBuffers == 0 && !ibuf.needsZero);
    rn_vk_render_batch_abort(b);
    assert(ibuf.needsZero && vk.unzeroedBuffers == 1);

    // Invalidate by depth image destruction -> destroys cached framebuffer cleanly.
    fb_cache_invalidate_image(&vk, &depthImg);
    assert(batchOptMock.fbDestroyCalls == 1);
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tg, 1, &dt, NULL, &draw, 1) == 0);
    assert(batchOptMock.fbCreateCalls == 2 && batchOptMock.fillCalls == 2 && !ibuf.needsZero);
    rn_vk_render_batch_abort(b);

    // Destroy render pipeline -> invalidates remaining cached framebuffer.
    rn_vk_render_destroy(&vk, rp);
    assert(batchOptMock.fbDestroyCalls == 2);
    fb_cache_clear(&vk);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int autoComplete;
    int checkExcl;
    uint64_t nextPool, nextCb, nextFence, nextQuery, nextBuf, nextMem;
    uint64_t submitted, signaledSeq;
    uint64_t fenceSerial[512];
    atomic_int activeRecorders;
    atomic_int maxConcurrentRecorders;
    atomic_int freedMems;
} concMock;

static void conc_note_recorder_enter(void) {
    if (!concMock.checkExcl) return;
    int cur = atomic_fetch_add_explicit(&concMock.activeRecorders, 1, memory_order_acq_rel) + 1;
    int prev = atomic_load_explicit(&concMock.maxConcurrentRecorders, memory_order_relaxed);
    while (cur > prev && !atomic_compare_exchange_weak_explicit(&concMock.maxConcurrentRecorders, &prev, cur, memory_order_relaxed, memory_order_relaxed)) {}
    assert(cur == 1);
}
static void conc_note_recorder_leave(void) {
    if (!concMock.checkExcl) return;
    int prev = atomic_fetch_sub_explicit(&concMock.activeRecorders, 1, memory_order_acq_rel);
    assert(prev == 1);
}

static VkResult conc_create_pool(VkDevice d, const VkCommandPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkCommandPool *p) {
    (void)d; (void)ci; (void)a;
    pthread_mutex_lock(&concMock.lock);
    *p = (VkCommandPool)(uintptr_t)(++concMock.nextPool);
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static void conc_destroy_pool(VkDevice d, VkCommandPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult conc_alloc_cb(VkDevice d, const VkCommandBufferAllocateInfo *ai, VkCommandBuffer *cb) {
    (void)d; (void)ai;
    pthread_mutex_lock(&concMock.lock);
    *cb = (VkCommandBuffer)(uintptr_t)(++concMock.nextCb);
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static void conc_free_cb(VkDevice d, VkCommandPool p, uint32_t c, const VkCommandBuffer *cb) { (void)d; (void)p; (void)c; (void)cb; }
static VkResult conc_reset_cb(VkCommandBuffer cb, VkCommandBufferResetFlags f) { (void)cb; (void)f; return VK_SUCCESS; }
static VkResult conc_begin_cb(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    (void)cb; (void)bi;
    conc_note_recorder_enter();
    return VK_SUCCESS;
}
static VkResult conc_end_cb(VkCommandBuffer cb) {
    (void)cb;
    conc_note_recorder_leave();
    return VK_SUCCESS;
}
static VkResult conc_create_fence(VkDevice d, const VkFenceCreateInfo *ci, const VkAllocationCallbacks *a, VkFence *f) {
    (void)d; (void)ci; (void)a;
    pthread_mutex_lock(&concMock.lock);
    uint64_t id = ++concMock.nextFence;
    concMock.fenceSerial[id & 511u] = 0;
    *f = (VkFence)(uintptr_t)id;
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static void conc_destroy_fence(VkDevice d, VkFence f, const VkAllocationCallbacks *a) { (void)d; (void)f; (void)a; }
static VkResult conc_reset_fences(VkDevice d, uint32_t c, const VkFence *f) { (void)d; (void)c; (void)f; return VK_SUCCESS; }
static VkResult conc_queue_submit(VkQueue q, uint32_t count, const VkSubmitInfo *si, VkFence f) {
    (void)q; (void)count; (void)si;
    pthread_mutex_lock(&concMock.lock);
    uint64_t seq = ++concMock.submitted;
    concMock.fenceSerial[(uintptr_t)f & 511u] = seq;
    pthread_cond_broadcast(&concMock.cond);
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static VkResult conc_wait_fences(VkDevice d, uint32_t c, const VkFence *f, VkBool32 all, uint64_t timeout) {
    (void)d; (void)c; (void)all; (void)timeout;
    pthread_mutex_lock(&concMock.lock);
    const uint64_t target = concMock.fenceSerial[(uintptr_t)f[0] & 511u];
    while (!concMock.autoComplete && concMock.signaledSeq < target)
        pthread_cond_wait(&concMock.cond, &concMock.lock);
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static void conc_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                         uint32_t mc, const VkMemoryBarrier *mb, uint32_t bc, const VkBufferMemoryBarrier *bb,
                         uint32_t ic, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)s; (void)d; (void)f; (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
    if (concMock.checkExcl) assert(atomic_load_explicit(&concMock.activeRecorders, memory_order_acquire) == 1);
}
static void conc_copy_image(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl,
                            uint32_t c, const VkImageCopy *r) {
    (void)cb; (void)s; (void)sl; (void)d; (void)dl; (void)c; (void)r;
    if (concMock.checkExcl) assert(atomic_load_explicit(&concMock.activeRecorders, memory_order_acquire) == 1);
}
static VkResult conc_create_qpool(VkDevice d, const VkQueryPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkQueryPool *qp) {
    (void)d; (void)ci; (void)a;
    pthread_mutex_lock(&concMock.lock);
    *qp = (VkQueryPool)(uintptr_t)(++concMock.nextQuery);
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static void conc_destroy_qpool(VkDevice d, VkQueryPool qp, const VkAllocationCallbacks *a) { (void)d; (void)qp; (void)a; }
static void conc_reset_qpool(VkCommandBuffer cb, VkQueryPool qp, uint32_t first, uint32_t count) {
    (void)cb; (void)qp; (void)first; (void)count;
    if (concMock.checkExcl) assert(atomic_load_explicit(&concMock.activeRecorders, memory_order_acquire) == 1);
}
static void conc_write_ts(VkCommandBuffer cb, VkPipelineStageFlagBits st, VkQueryPool qp, uint32_t q) {
    (void)cb; (void)st; (void)qp; (void)q;
    if (concMock.checkExcl) assert(atomic_load_explicit(&concMock.activeRecorders, memory_order_acquire) == 1);
}
static VkResult conc_get_qresults(VkDevice d, VkQueryPool qp, uint32_t first, uint32_t count, size_t sz, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    (void)d; (void)qp; (void)first; (void)count; (void)stride; (void)flags;
    if (sz >= sizeof(uint64_t)) *(uint64_t *)data = 123456ull;
    return VK_SUCCESS;
}
static VkResult conc_create_buf(VkDevice d, const VkBufferCreateInfo *ci, const VkAllocationCallbacks *a, VkBuffer *b) {
    (void)d; (void)ci; (void)a;
    pthread_mutex_lock(&concMock.lock);
    *b = (VkBuffer)(uintptr_t)(++concMock.nextBuf);
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static void conc_destroy_buf(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) { (void)d; (void)b; (void)a; }
static void conc_buf_reqs(VkDevice d, VkBuffer b, VkMemoryRequirements *mr) {
    (void)d; (void)b;
    mr->size = RN_VK_BUF_SLAB_MAX + 4096;
    mr->alignment = 64;
    mr->memoryTypeBits = 2u;
}
static VkResult conc_alloc_mem(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    (void)d; (void)ai; (void)a;
    pthread_mutex_lock(&concMock.lock);
    *m = (VkDeviceMemory)(uintptr_t)(++concMock.nextMem);
    pthread_mutex_unlock(&concMock.lock);
    return VK_SUCCESS;
}
static void conc_free_mem(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)m; (void)a;
    atomic_fetch_add_explicit(&concMock.freedMems, 1, memory_order_acq_rel);
}
static VkResult conc_bind_buf(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) { (void)d; (void)b; (void)m; (void)o; return VK_SUCCESS; }
static VkResult conc_map_mem(VkDevice d, VkDeviceMemory m, VkDeviceSize o, VkDeviceSize s, VkMemoryMapFlags f, void **p) {
    (void)d; (void)m; (void)o; (void)s; (void)f;
    static uint8_t dummy[64];
    *p = dummy;
    return VK_SUCCESS;
}

typedef struct {
    rn_vk *vk;
    pthread_mutex_t qLock;
    pthread_cond_t qCond;
    rn_vk_render_batch *ring[32];
    unsigned head, tail, count;
    int done;
    unsigned iters;
    rn_vk_image *imgA, *imgB;
} conc_stress_ctx;

static void *conc_async_producer(void *arg) {
    conc_stress_ctx *ctx = arg;
    for (unsigned i = 0; i < ctx->iters; i++) {
        rn_vk_render_batch *b = NULL;
        while (!(b = rn_vk_render_batch_begin_async(ctx->vk))) sched_yield();
        assert(b->slot > 0 && ctx->vk->asyncRecording == 1);
        ctx->vk->nStoreProxies = 0;
        ctx->vk->sampledBytes = 0;
        b->opCount = 1;
        assert(ctx->vk->asyncRecording == 1 && ctx->vk->nStoreProxies == 0);
        assert(rn_vk_render_batch_submit(b) == 0);
        pthread_mutex_lock(&ctx->qLock);
        while (ctx->count == 32) pthread_cond_wait(&ctx->qCond, &ctx->qLock);
        ctx->ring[ctx->tail] = b;
        ctx->tail = (ctx->tail + 1u) & 31u;
        ctx->count++;
        pthread_cond_signal(&ctx->qCond);
        pthread_mutex_unlock(&ctx->qLock);
    }
    pthread_mutex_lock(&ctx->qLock);
    ctx->done = 1;
    pthread_cond_broadcast(&ctx->qCond);
    pthread_mutex_unlock(&ctx->qLock);
    return NULL;
}

static void *conc_sync_contender(void *arg) {
    conc_stress_ctx *ctx = arg;
    for (unsigned i = 0; i < ctx->iters; i++) {
        if ((i % 3u) == 0u) {
            rn_vk_render_batch *b = rn_vk_render_batch_begin(ctx->vk);
            assert(b && !b->slot && ctx->vk->asyncRecording == 0);
            b->opCount = 1;
            assert(rn_vk_render_batch_finish(b) == 0);
        } else if ((i % 3u) == 1u) {
            assert(rn_vk_image_copy(ctx->vk, ctx->imgA, ctx->imgB) == 0);
        } else {
            uint64_t cpuNs = 0, gpuNs = 0;
            assert(rn_vk_sample_timestamps(ctx->vk, &cpuNs, &gpuNs) == 1 && gpuNs == 123456ull);
        }
    }
    return NULL;
}

static void *conc_async_retiree(void *arg) {
    conc_stress_ctx *ctx = arg;
    unsigned retired = 0;
    for (;;) {
        pthread_mutex_lock(&ctx->qLock);
        while (ctx->count == 0 && !ctx->done) pthread_cond_wait(&ctx->qCond, &ctx->qLock);
        if (ctx->count == 0 && ctx->done) {
            pthread_mutex_unlock(&ctx->qLock);
            break;
        }
        rn_vk_render_batch *b = ctx->ring[ctx->head];
        ctx->head = (ctx->head + 1u) & 31u;
        ctx->count--;
        pthread_cond_signal(&ctx->qCond);
        pthread_mutex_unlock(&ctx->qLock);
        assert(rn_vk_render_batch_retire(b) == 0);
        retired++;
    }
    assert(retired == ctx->iters);
    return NULL;
}

static void test_async_record_sync_concurrency(void) {
    memset(&concMock, 0, sizeof(concMock));
    assert(!pthread_mutex_init(&concMock.lock, NULL));
    assert(!pthread_cond_init(&concMock.cond, NULL));
    rn_vk *savedReadbackVk = g_readback_vk;

    rn_vk vk = {0};
    assert(!pthread_mutex_init(&vk.recordLock, NULL));
    assert(!pthread_mutex_init(&vk.submitLock, NULL));
    assert(!pthread_mutex_init(&vk.renderPoolLock, NULL));
    assert(!pthread_mutex_init(&vk.slabLock, NULL));
    assert(!pthread_mutex_init(&vk.retireLock, NULL));
    vk.slabInit = 1;
    vk.retireInit = 1;
    vk.pool = (VkCommandPool)(uintptr_t)0x100;
    vk.timestampValidBits = 36;
    vk.timestampMask = (UINT64_C(1) << 36) - 1;
    vk.mp.memoryTypeCount = 2;
    vk.mp.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    vk.mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    vk.CreateCommandPool = conc_create_pool;
    vk.DestroyCommandPool = conc_destroy_pool;
    vk.AllocateCommandBuffers = conc_alloc_cb;
    vk.FreeCommandBuffers = conc_free_cb;
    vk.ResetCommandBuffer = conc_reset_cb;
    vk.BeginCommandBuffer = conc_begin_cb;
    vk.EndCommandBuffer = conc_end_cb;
    vk.CreateFence = conc_create_fence;
    vk.DestroyFence = conc_destroy_fence;
    vk.ResetFences = conc_reset_fences;
    vk.QueueSubmit = conc_queue_submit;
    vk.WaitForFences = conc_wait_fences;
    vk.CmdPipelineBarrier = conc_barrier;
    vk.CmdCopyImage = conc_copy_image;
    vk.CreateQueryPool = conc_create_qpool;
    vk.DestroyQueryPool = conc_destroy_qpool;
    vk.CmdResetQueryPool = conc_reset_qpool;
    vk.CmdWriteTimestamp = conc_write_ts;
    vk.GetQueryPoolResults = conc_get_qresults;
    vk.CreateBuffer = conc_create_buf;
    vk.DestroyBuffer = conc_destroy_buf;
    vk.GetBufferMemoryRequirements = conc_buf_reqs;
    vk.AllocateMemory = conc_alloc_mem;
    vk.FreeMemory = conc_free_mem;
    vk.BindBufferMemory = conc_bind_buf;
    vk.MapMemory = conc_map_mem;

    // Phase 1: Async recording holds recordLock while releasing submitLock, and defers
    // cross-thread resource destruction until unlock_record even when nothing is in flight.
    rn_vk_buffer *b1 = rn_vk_buffer_create(&vk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(b1 && b1->mem);
    b1->noCache = 1;
    rn_vk_render_batch *ab = rn_vk_render_batch_begin_async(&vk);
    assert(ab && ab->slot > 0);
    assert(pthread_mutex_trylock(&vk.recordLock) == EBUSY);
    assert(pthread_mutex_trylock(&vk.submitLock) == 0);
    pthread_mutex_unlock(&vk.submitLock);
    destroy_work dw1 = {.vk = &vk, .buf = b1};
    pthread_t dt1;
    assert(!pthread_create(&dt1, NULL, destroy_buf_thread, &dw1));
    assert(!pthread_join(dt1, NULL));
    assert(atomic_load(&concMock.freedMems) == 0);
    rn_vk_render_batch_abort(ab);
    assert(atomic_load(&concMock.freedMems) == 1);

    // Phase 2: While frame 1 is in flight AND frame 2 is recording asynchronously:
    //  - retiring frame 1 on another thread succeeds without taking recordLock
    //  - a resource destroyed while frame 2 is recording stays deferred past frame 1's retirement
    //    and is freed only after frame 2 finishes.
    rn_vk_render_batch *f1 = rn_vk_render_batch_begin_async(&vk);
    assert(f1);
    f1->opCount = 1;
    assert(rn_vk_render_batch_submit(f1) == 0);

    rn_vk_render_batch *f2 = rn_vk_render_batch_begin_async(&vk);
    assert(f2);
    f2->opCount = 1;
    rn_vk_buffer *b2 = rn_vk_buffer_create(&vk, RN_VK_BUF_SLAB_MAX + 4096);
    assert(b2 && b2->mem);
    b2->noCache = 1;
    destroy_work dw2 = {.vk = &vk, .buf = b2};
    pthread_t dt2;
    assert(!pthread_create(&dt2, NULL, destroy_buf_thread, &dw2));
    assert(!pthread_join(dt2, NULL));
    assert(atomic_load(&concMock.freedMems) == 1);

    pthread_mutex_lock(&concMock.lock);
    concMock.signaledSeq = 1;
    pthread_cond_broadcast(&concMock.cond);
    pthread_mutex_unlock(&concMock.lock);
    retire_work rw1 = {.batch = f1};
    pthread_t rt1;
    assert(!pthread_create(&rt1, NULL, retire_frame, &rw1));
    assert(!pthread_join(rt1, NULL) && rw1.result == 0);
    assert(atomic_load(&concMock.freedMems) == 1);

    assert(rn_vk_render_batch_submit(f2) == 0);
    assert(atomic_load(&concMock.freedMems) == 1);
    pthread_mutex_lock(&concMock.lock);
    concMock.signaledSeq = 2;
    pthread_cond_broadcast(&concMock.cond);
    pthread_mutex_unlock(&concMock.lock);
    assert(rn_vk_render_batch_retire(f2) == 0);
    assert(atomic_load(&concMock.freedMems) == 2);

    // Phase 3: Multi-threaded concurrency stress: async recording + concurrent sync paths + concurrent retire.
    concMock.autoComplete = 1;
    concMock.checkExcl = 1;
    rn_vk_image imgA = {.img = (VkImage)(uintptr_t)1, .w = 4, .h = 4, .d = 1, .levels = 1, .layers = 1,
        .fmt = VK_FORMAT_B8G8R8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .initialized = 1};
    rn_vk_image imgB = {.img = (VkImage)(uintptr_t)2, .w = 4, .h = 4, .d = 1, .levels = 1, .layers = 1,
        .fmt = VK_FORMAT_B8G8R8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .initialized = 1};
    conc_stress_ctx ctx = {.vk = &vk, .iters = 150, .imgA = &imgA, .imgB = &imgB};
    assert(!pthread_mutex_init(&ctx.qLock, NULL));
    assert(!pthread_cond_init(&ctx.qCond, NULL));
    pthread_t tAsync, tSync, tRetire;
    assert(!pthread_create(&tAsync, NULL, conc_async_producer, &ctx));
    assert(!pthread_create(&tSync, NULL, conc_sync_contender, &ctx));
    assert(!pthread_create(&tRetire, NULL, conc_async_retiree, &ctx));
    assert(!pthread_join(tAsync, NULL));
    assert(!pthread_join(tSync, NULL));
    assert(!pthread_join(tRetire, NULL));
    assert(atomic_load(&concMock.maxConcurrentRecorders) == 1);
    assert(atomic_load(&concMock.activeRecorders) == 0);
    assert(vk.frameSlots == 0 && vk.submitted == vk.completed);

    // Phase 4: Async begin/abort and async success-path retire must not contend on submitLock.
    rn_vk_render_batch *f3 = rn_vk_render_batch_begin_async(&vk);
    assert(f3 && f3->slot > 0);
    f3->opCount = 1;
    assert(rn_vk_render_batch_submit(f3) == 0);
    const uint64_t f3Serial = f3->serial;
    // Hold submitLock on this thread (simulating an in-flight QueueSubmit) while another
    // thread retires f3 and this thread opens+aborts a concurrent async batch.
    pthread_mutex_lock(&vk.submitLock);
    rn_vk_render_batch *f4 = rn_vk_render_batch_begin_async(&vk);
    assert(f4 && f4->slot > 0 && f4->slot != f3->slot);
    rn_vk_render_batch_abort(f4);
    retire_work rw3 = {.batch = f3};
    pthread_t rt3;
    assert(!pthread_create(&rt3, NULL, retire_frame, &rw3));
    assert(!pthread_join(rt3, NULL) && rw3.result == 0);
    assert(__atomic_load_n(&vk.completed, __ATOMIC_ACQUIRE) >= f3Serial);
    pthread_mutex_unlock(&vk.submitLock);
    assert(vk.frameSlots == 0 && vk.submitted == vk.completed);

    for (unsigned i = 0; i < vk.batchPoolCount; i++) {
        free(vk.batchPool[i]->changed);
        free(vk.batchPool[i]->readback);
        free(vk.batchPool[i]);
    }
    g_readback_vk = savedReadbackVk;
    pthread_cond_destroy(&ctx.qCond);
    pthread_mutex_destroy(&ctx.qLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
    pthread_cond_destroy(&concMock.cond);
    pthread_mutex_destroy(&concMock.lock);
}

static struct {
    unsigned dispatches, updates, binds, pushes;
    uint32_t lastPush[4], lastGx, lastGy, lastGz;
    VkDescriptorSet lastSet;
    VkBuffer lastSrcBuf, lastDstBuf;
} pitchExportMock;
static VkResult pitch_create_dp(VkDevice d, const VkDescriptorPoolCreateInfo *ci, const VkAllocationCallbacks *a, VkDescriptorPool *p) {
    (void)d; (void)ci; (void)a; *p = (VkDescriptorPool)(uintptr_t)0x9001; return VK_SUCCESS;
}
static void pitch_destroy_dp(VkDevice d, VkDescriptorPool p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult pitch_alloc_ds(VkDevice d, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *sets) {
    (void)d;
    for (uint32_t i = 0; i < ai->descriptorSetCount; i++) sets[i] = (VkDescriptorSet)(uintptr_t)(0x9100 + i);
    return VK_SUCCESS;
}
static void pitch_update_ds(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c) {
    (void)d; (void)nc; (void)c;
    pitchExportMock.updates += nw;
    if (nw >= 2 && w[0].pBufferInfo && w[1].pBufferInfo) {
        pitchExportMock.lastSrcBuf = w[0].pBufferInfo->buffer;
        pitchExportMock.lastDstBuf = w[1].pBufferInfo->buffer;
    }
}
static void pitch_bind_pipe(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { (void)cb; (void)bp; (void)p; pitchExportMock.binds++; }
static void pitch_bind_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl, uint32_t fs, uint32_t sc, const VkDescriptorSet *s, uint32_t dc, const uint32_t *doff) {
    (void)cb; (void)bp; (void)pl; (void)fs; (void)sc; (void)dc; (void)doff;
    if (sc && s) pitchExportMock.lastSet = s[0];
}
static void pitch_push(VkCommandBuffer cb, VkPipelineLayout pl, VkShaderStageFlags sf, uint32_t off, uint32_t sz, const void *v) {
    (void)cb; (void)pl; (void)sf; (void)off;
    pitchExportMock.pushes++;
    if (sz == sizeof(pitchExportMock.lastPush) && v) memcpy(pitchExportMock.lastPush, v, sz);
}
static void pitch_dispatch(VkCommandBuffer cb, uint32_t gx, uint32_t gy, uint32_t gz) {
    (void)cb;
    pitchExportMock.dispatches++;
    pitchExportMock.lastGx = gx; pitchExportMock.lastGy = gy; pitchExportMock.lastGz = gz;
}

static void test_sim_host_bounce_and_pitched_export(void) {
    unsetenv("RN_PROFILE_PIPELINE");
    configure_profile();
    unsetenv("RN_VK_DIRECT_TRANSFER");
    configure_vk_env();
    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.CmdCopyBuffer = bounce_copy_buffer;
    svk.CmdCopyBufferToImage = bounce_buf_to_img;
    svk.CmdCopyImageToBuffer = bounce_img_to_buf;
    svk.CreateDescriptorPool = pitch_create_dp;
    svk.DestroyDescriptorPool = pitch_destroy_dp;
    svk.AllocateDescriptorSets = pitch_alloc_ds;
    svk.UpdateDescriptorSets = pitch_update_ds;
    svk.CmdBindPipeline = pitch_bind_pipe;
    svk.CmdBindDescriptorSets = pitch_bind_ds;
    svk.CmdPushConstants = pitch_push;
    svk.CmdDispatch = pitch_dispatch;
    svk.maxComputeGroupCount[0] = 65535;
    svk.maxComputeGroupCount[1] = 65535;
    svk.maxComputeGroupCount[2] = 65535;
    slabMock.reqSize = RN_VK_BOUNCE_BYTES;
    slabMock.reqAlign = 4096;

    // 1. Host-import cache budget scales with VRAM-derived cacheBytesLimit while preserving small/handbuilt limits.
    svk.cacheBytesLimit = 0;
    assert(image_cache_host_import_limit(&svk) == RN_VK_IMAGE_CACHE_HOST_IMPORT_BYTES);
    svk.cacheBytesLimit = 10u << 20;
    assert(image_cache_host_import_limit(&svk) == (10u << 20));
    svk.cacheBytesLimit = 341u << 20;
    assert(image_cache_host_import_limit(&svk) == (341u << 20) / 3u * 2u);
    svk.cacheBytesLimit = 512u << 20;
    assert(image_cache_host_import_limit(&svk) == (256u << 20));

    // 2. Host copy bounce: non-VRAM GART source bounces through vk->bounce; shared VRAM source copies direct.
    rn_vk_image sim = {.w = 1170, .h = 2532, .d = 1, .layers = 1, .levels = 1, .texel = 4, .format = RN_VK_BGRA8,
        .img = (VkImage)(uintptr_t)0x6100, .initialized = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .samples = VK_SAMPLE_COUNT_1_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D};
    const size_t pitch = 4736;
    const size_t span = (size_t)(sim.h - 1) * pitch + (size_t)sim.w * sim.texel;
    rn_vk_buffer hostSrc = {.buf = (VkBuffer)(uintptr_t)0x5100, .size = pitch * sim.h, .externalHost = 1, .inVram = 0};
    rn_vk_buffer vramSrc = {.buf = (VkBuffer)(uintptr_t)0x5200, .size = pitch * sim.h, .externalHost = 1, .inVram = 1};
    rn_vk_render_batch batch = {.vk = &svk, .cb = (VkCommandBuffer)(uintptr_t)0x777, .slot = 1};
    rn_vk_host_copy hc = {.image = &sim, .source = &hostSrc, .pitch = pitch, .offset = 0};
    memset(&bounceMock, 0, sizeof(bounceMock));
    assert(batch_encode_host_copies(&batch, &hc, 1) == 1);
    assert(svk.bounce && bounceMock.bufferCopies == 1 && bounceMock.bufToImg == 1);
    assert(bounceMock.lastSrc == hostSrc.buf && bounceMock.lastDst == svk.bounce && bounceMock.lastSize == span);
    assert(bounceMock.imgCopySrc == svk.bounce);
    free(batch.changed);

    rn_vk_render_batch batchVram = {.vk = &svk, .cb = (VkCommandBuffer)(uintptr_t)0x777, .slot = 1};
    rn_vk_host_copy vc = {.image = &sim, .source = &vramSrc, .pitch = pitch, .offset = 0};
    memset(&bounceMock, 0, sizeof(bounceMock));
    assert(batch_encode_host_copies(&batchVram, &vc, 1) == 1);
    assert(bounceMock.bufferCopies == 0 && bounceMock.bufToImg == 1 && bounceMock.imgCopySrc == vramSrc.buf);
    free(batchVram.changed);

    // 3. Pitched host export uses bounce + exportPitcher compute shader with per-slot descriptor sets.
    rn_vk_compute_variant fakeVar = {.pipe = (VkPipeline)(uintptr_t)0x8300};
    rn_vk_compute fakePitcher = {.dsl = (VkDescriptorSetLayout)(uintptr_t)0x8100,
        .pl = (VkPipelineLayout)(uintptr_t)0x8200, .variants = &fakeVar, .nvariants = 1, .variantsCap = 1};
    svk.exportPitcher = &fakePitcher;
    svk.exportPitchPool = (VkDescriptorPool)(uintptr_t)0x9001;
    for (unsigned i = 0; i < (RN_VK_FRAME_SLOTS + 1) * RN_VK_EXPORT_PITCH_SETS_PER_SLOT; i++)
        svk.exportPitchSets[i] = (VkDescriptorSet)(uintptr_t)(0x9100 + i);
    rn_vk_buffer wbDst = {.buf = (VkBuffer)(uintptr_t)0x5300, .size = pitch * sim.h + 4096, .externalHost = 1, .inVram = 0};
    rn_batch_readback rb = {.image = &sim};
    rn_vk_render_batch expBatch = {.vk = &svk, .cb = (VkCommandBuffer)(uintptr_t)0x777, .slot = 2,
        .count = 1, .readback = &rb, .readbackCount = 1};
    memset(&bounceMock, 0, sizeof(bounceMock));
    memset(&pitchExportMock, 0, sizeof(pitchExportMock));
    assert(batch_export_image(&expBatch, &sim, &wbDst, pitch, 4096, 1) == 1);
    assert(bounceMock.imgToBuf == 1 && bounceMock.imgCopyDst == svk.bounce);
    assert(pitchExportMock.dispatches == 1 && pitchExportMock.lastSrcBuf == svk.bounce && pitchExportMock.lastDstBuf == wbDst.buf);
    assert(pitchExportMock.lastSet == svk.exportPitchSets[2 * RN_VK_EXPORT_PITCH_SETS_PER_SLOT]);
    assert(pitchExportMock.lastPush[0] == 1170u && pitchExportMock.lastPush[1] == 1184u &&
           pitchExportMock.lastPush[2] == 2532u && pitchExportMock.lastPush[3] == 1024u);
    assert(pitchExportMock.lastGx == ((1170u + 3u) / 4u + 63u) / 64u && pitchExportMock.lastGy == 2532u);
    // Second pitched export in the same async batch consumes a distinct descriptor set.
    assert(batch_export_image(&expBatch, &sim, &wbDst, pitch, 4096, 1) == 1);
    assert(expBatch.exportPitchUsed == 2);
    assert(pitchExportMock.lastSet == svk.exportPitchSets[2 * RN_VK_EXPORT_PITCH_SETS_PER_SLOT + 1]);
    // Packed export (pitch == rowBytes) still uses transfer copy without compute dispatch.
    memset(&bounceMock, 0, sizeof(bounceMock));
    assert(batch_export_image(&expBatch, &sim, &wbDst, (size_t)sim.w * sim.texel, 0, 1) == 1);
    assert(bounceMock.bufferCopies == 1 && pitchExportMock.dispatches == 2);

    // 4. Unzeroed staging helper preserves sentinel bytes until cleared and clears gpudirty.
    uint8_t fakeStageMem[64];
    memset(fakeStageMem, 0x5A, sizeof(fakeStageMem));
    rn_vk_buffer fakeStage = {.map = fakeStageMem, .size = sizeof(fakeStageMem)};
    rn_vk_image staged = {.w = 4, .h = 4, .d = 1, .layers = 1, .levels = 1, .texel = 4,
        .stage = &fakeStage, .stageNeedsZero = 1, .gpudirty = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .samples = VK_SAMPLE_COUNT_1_BIT};
    assert(rn_vk_image_staging_unzeroed(&staged) == fakeStageMem);
    assert(fakeStageMem[0] == 0x5A && atomic_load_explicit(&staged.stageNeedsZero, memory_order_acquire) == 1);
    rn_vk_image_clear_stage_needs_zero(&staged);
    assert(atomic_load_explicit(&staged.stageNeedsZero, memory_order_acquire) == 0 && staged.gpudirty == 0);

    svk.exportPitcher = NULL;
    svk.exportPitchPool = VK_NULL_HANDLE;
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

typedef struct {
    rn_vk *vk;
    rn_vk_image *image;
    const uint8_t *buf;
    size_t len;
    _Atomic int *go;
    _Atomic unsigned *failures;
} stage_zero_race_ctx;

static void *stage_zero_race_worker(void *arg) {
    stage_zero_race_ctx *ctx = arg;
    while (!atomic_load_explicit(ctx->go, memory_order_acquire)) {}
    if (!rn_vk_image_ensure_staging_ex(ctx->vk, ctx->image, 1)) {
        atomic_fetch_add(ctx->failures, 1);
        return NULL;
    }
    for (size_t i = 0; i < ctx->len; i++) {
        if (ctx->buf[i] != 0) {
            atomic_fetch_add(ctx->failures, 1);
            break;
        }
    }
    return NULL;
}

static void test_stage_needs_zero_concurrency(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    const size_t len = 256u * 1024u;
    uint8_t *mem = malloc(len);
    assert(mem);
    rn_vk_buffer stage = {.map = mem, .size = len};
    rn_vk_image img = {.w = 256, .h = 256, .d = 1, .layers = 1, .levels = 1, .texel = 4,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .samples = VK_SAMPLE_COUNT_1_BIT};
    atomic_store_explicit(&img.stage, &stage, memory_order_release);

    for (unsigned round = 0; round < 32; round++) {
        memset(mem, 0xA5, len);
        atomic_store_explicit(&img.stageNeedsZero, 1, memory_order_release);
        _Atomic int go = 0;
        _Atomic unsigned failures = 0;
        stage_zero_race_ctx ctx = {&svk, &img, mem, len, &go, &failures};
        pthread_t threads[8];
        for (unsigned t = 0; t < 8; t++)
            assert(pthread_create(&threads[t], NULL, stage_zero_race_worker, &ctx) == 0);
        atomic_store_explicit(&go, 1, memory_order_release);
        for (unsigned t = 0; t < 8; t++) pthread_join(threads[t], NULL);
        assert(atomic_load(&failures) == 0);
        assert(atomic_load_explicit(&img.stageNeedsZero, memory_order_acquire) == 0);
    }
    free(mem);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
}

static struct {
    unsigned barriers;
    unsigned renderPassBegins;
    unsigned destroyedFbs;
    unsigned updateCalls;
    VkDescriptorType lastWriteType[2];
} bugfixMock;

static void bugfix_pipeline_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d,
                                    VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *mb,
                                    uint32_t nb, const VkBufferMemoryBarrier *bb,
                                    uint32_t ni, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)s; (void)d; (void)f; (void)nm; (void)mb; (void)nb; (void)bb; (void)ni; (void)ib;
    bugfixMock.barriers++;
}

static void check_copy_regions(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *r) {
    assert(cb && src && dst && src != dst && count == 3);
    assert(r[0].srcOffset == 0 && r[0].dstOffset == 4 && r[0].size == 8);
    assert(r[1].srcOffset == 12 && r[1].dstOffset == 32 && r[1].size == 12);
    assert(r[2].srcOffset == 0 && r[2].dstOffset == 124 && r[2].size == 4);
    bounceMock.bufferCopies++;
}

static void test_buffer_copy_regions(void) {
    rn_vk vk = {.CmdPipelineBarrier = bugfix_pipeline_barrier, .CmdCopyBuffer = check_copy_regions};
    rn_vk_render_batch batch = {.vk = &vk, .cb = (VkCommandBuffer)(uintptr_t)0x10};
    rn_vk_buffer a = {.buf = (VkBuffer)(uintptr_t)1, .size = 128};
    rn_vk_buffer b = {.buf = (VkBuffer)(uintptr_t)2, .size = 128, .capacity = 256};
    rn_vk_buffer c = {.buf = (VkBuffer)(uintptr_t)3, .size = 128};
    rn_vk_buffer_copy_region r[] = {{0, 4, 8}, {12, 32, 12}, {0, 124, 4}};
    bugfixMock.barriers = bounceMock.bufferCopies = 0;
    // Repeated reads are legal. A bad tail must not record a valid prefix,
    // consume an implicit clear, or alter the next transfer's barrier.
    const rn_vk_buffer_copy_region invalid[] = {
        {0, 40, 8}, {0, 0, 4}, {0, 124, 8}, {UINT64_MAX - 3, 124, 4}, {4, 48, 0}, {1, 48, 4},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        r[2] = invalid[i];
        assert(!rn_vk_render_batch_try_copy_regions(&batch, &a, &b, r, 3));
    }
    r[2] = (rn_vk_buffer_copy_region){0, 124, 4};
    assert(!rn_vk_render_batch_try_copy_regions(&batch, &a, &a, r, 3));
    assert(!rn_vk_render_batch_try_copy_regions(&batch, &a, &b, r, RN_VK_BUFFER_COPY_REGIONS + 1));
    a.needsZero = 1;
    assert(!rn_vk_render_batch_try_copy_regions(&batch, &a, &b, r, 3) && a.needsZero);
    a.needsZero = 0;
    b.externalHost = 1;
    assert(!rn_vk_render_batch_try_copy_regions(&batch, &a, &b, r, 3));
    assert(rn_vk_buffer_is_external_host(&b) && !rn_vk_buffer_is_external_host(&a));
    b.externalHost = 0;
    assert(!batch.opCount && !bugfixMock.barriers && !bounceMock.bufferCopies);
    assert(rn_vk_render_batch_try_copy_regions(&batch, &a, &b, r, 3));
    assert(rn_vk_render_batch_try_copy_regions(&batch, &a, &b, r, 3)); // WAW
    assert(rn_vk_render_batch_try_copy_regions(&batch, &b, &c, r, 3)); // RAW
    assert(rn_vk_render_batch_try_copy_regions(&batch, &a, &b, r, 3)); // WAR
    assert(bugfixMock.barriers == 4 && bounceMock.bufferCopies == 4);
    b.externalHost = 1;
    assert(rn_vk_render_batch_try_copy_regions_non_alias(&batch, &a, &b, r, 3));
    b.externalHost = 0;
    assert(bugfixMock.barriers == 5 && bounceMock.bufferCopies == 5);
}

// Model Vulkan's word-rounded VK_WHOLE_SIZE against the actual allocation,
// not the potentially shorter logical Metal buffer.
static void model_fill(VkCommandBuffer cb, VkBuffer dst, VkDeviceSize off, VkDeviceSize size, uint32_t word) {
    const rn_vk_buffer *d = (const rn_vk_buffer *)(uintptr_t)dst;
    assert(cb && off < buffer_capacity(d) && !(off & 3));
    if (size == VK_WHOLE_SIZE) size = (buffer_capacity(d) - off) & ~UINT64_C(3);
    assert(!(size & 3) && size <= buffer_capacity(d) - off);
    memset((uint8_t *)d->map + off, (uint8_t)word, size);
}

static void model_fill_edges(VkCommandBuffer cb, VkBuffer src, VkBuffer dst, uint32_t count, const VkBufferCopy *r) {
    const rn_vk_buffer *s = (const rn_vk_buffer *)(uintptr_t)src, *d = (const rn_vk_buffer *)(uintptr_t)dst;
    assert(cb && count && count <= 2);
    for (unsigned i = 0; i < count; i++) {
        assert(r[i].size && r[i].srcOffset + r[i].size <= s->size && r[i].dstOffset + r[i].size <= d->size);
        memcpy((uint8_t *)d->map + r[i].dstOffset, (uint8_t *)s->map + r[i].srcOffset, r[i].size);
    }
}

static void test_buffer_fill_limits(void) {
    rn_vk vk = {.CmdPipelineBarrier = bugfix_pipeline_barrier, .CmdFillBuffer = model_fill, .CmdCopyBuffer = model_fill_edges};
    rn_vk_render_batch batch = {.vk = &vk, .cb = (VkCommandBuffer)(uintptr_t)1};
    uint8_t data[32], expected[32], temp[256];
    rn_vk_buffer dst = {.buf = (VkBuffer)(uintptr_t)&dst, .map = data};
    rn_vk_buffer upload = {.buf = (VkBuffer)(uintptr_t)&upload, .map = temp, .capacity = sizeof(temp)};
    pthread_mutex_init(&vk.renderPoolLock, NULL);
    dst.size = 15;
    assert(!rn_vk_render_batch_fill_buffer(&batch, &dst, 0, 15, 1, NULL));
    assert(rn_vk_render_batch_fill_buffer(&batch, &dst, 12, 4, 1, NULL) == -1);
    assert(!batch.inTransferStream && !batch.opCount);
    for (unsigned pooled = 0; pooled <= 1; pooled++) {
        dst.capacity = pooled ? sizeof(data) : 0;
        for (dst.size = 15; dst.size <= 16; dst.size++) {
            for (size_t i = 0; i < dst.size; i++) for (size_t end = i + 1; end <= dst.size; end++) {
                memset(data, 0x5a, sizeof(data));
                memset(expected, 0x5a, sizeof(expected));
                memset(expected + i, 0xc3, end - i);
                vk.uploadCache[0] = &upload;
                rn_vk_buffer *scratch = NULL;
                assert(rn_vk_render_batch_fill_buffer(&batch, &dst, i, end - i, 0xc3, &scratch) == 1);
                assert(!memcmp(data, expected, sizeof(data)));
                assert(scratch == (((i | end) & 3) ? &upload : NULL));
            }
        }
    }
    pthread_mutex_destroy(&vk.renderPoolLock);
}

static unsigned clearDependencies;
static void model_clear_dependency(VkCommandBuffer cb, const VkDependencyInfo *dep) {
    assert(cb && dep && dep->memoryBarrierCount == 1);
    const VkMemoryBarrier2 *barrier = dep->pMemoryBarriers;
    if ((barrier->srcAccessMask & VK_ACCESS_2_TRANSFER_WRITE_BIT) &&
        (barrier->dstAccessMask & (VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT)))
        clearDependencies++;
}

static void test_private_buffer_initialization(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.CreateBuffer = arena_create_buf;
    vk.GetBufferMemoryRequirements = arena_buf_reqs;
    vk.CmdFillBuffer = model_fill;
    vk.CmdCopyBuffer = model_fill_edges;
    vk.sync2 = 1;
    vk.CmdPipelineBarrier2 = model_clear_dependency;
    uint8_t data[32], readback[32];
    rn_vk_buffer out = {.buf = (VkBuffer)(uintptr_t)&out, .map = readback, .size = sizeof(readback)};
    rn_vk_buffer *local = rn_vk_buffer_create_private(&vk, 15);
    assert(local && !local->map && local->needsZero && rn_vk_buffer_length(local) == 15);
    // Only the mock commands can see the deliberately dirty device storage.
    local->buf = (VkBuffer)(uintptr_t)local;
    local->map = data;
    memset(data, 0xa5, sizeof(data));
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch && rn_vk_render_batch_fill_buffer(batch, local, 15, 0, 1, NULL) == 1);
    assert(rn_vk_render_batch_fill_buffer(batch, local, 12, 4, 1, NULL) == -1 && local->needsZero);
    clearDependencies = 0;
    assert(rn_vk_render_batch_fill_buffer(batch, local, 4, 4, 0x39, NULL) == 1);
    for (unsigned i = 0; i < 15; i++) assert(data[i] == (i >= 4 && i < 8 ? 0x39 : 0));
    assert(arena_req_bytes == 16 && buffer_capacity(local) == arena_req_bytes);
    for (unsigned i = 16; i < sizeof(data); i++) assert(data[i] == 0xa5);
    assert(!local->needsZero && clearDependencies == 1);
    rn_vk_render_batch_abort(batch);
    assert(local->needsZero && vk.unzeroedBuffers == 1);

    // Even a complete replacement that skips the clear has to roll back
    // on rejection. On retry a first read must see zeros, not that data.
    batch = rn_vk_render_batch_begin(&vk);
    memset(readback, 0x62, sizeof(readback));
    assert(batch && rn_vk_render_batch_copy_buffer(batch, &out, 0, local, 0, 15) == 1);
    assert(!local->needsZero && !vk.unzeroedBuffers);
    vk.QueueSubmit = submit;
    gpu.reject = 1;
    assert(rn_vk_render_batch_finish(batch) == 2);
    gpu.reject = 0;
    assert(local->needsZero && vk.unzeroedBuffers == 1);
    vk.QueueSubmit = slab_sync_submit;
    clearDependencies = 0;
    assert(rn_vk_buffer_copy(&vk, local, 0, &out, 1, 15));
    assert(!local->needsZero && !vk.unzeroedBuffers && clearDependencies == 1);
    for (unsigned i = 0; i < sizeof(readback); i++) assert(readback[i] == (i && i < 16 ? 0 : 0x62));
    rn_vk_buffer_destroy(&vk, local);
    assert(!rn_vk_buffer_create_private(&vk, SIZE_MAX));
    batch_pool_clear(&vk);
    slab_purge_empty(&vk, 0, 0);
    destroy_slab_mock_locks(&vk);
}

static void bugfix_begin_rp(VkCommandBuffer cb, const VkRenderPassBeginInfo *info, VkSubpassContents c) {
    (void)cb; (void)info; (void)c;
    bugfixMock.renderPassBegins++;
}

static void bugfix_destroy_fb(VkDevice dev, VkFramebuffer fb, const VkAllocationCallbacks *a) {
    (void)dev; (void)fb; (void)a;
    bugfixMock.destroyedFbs++;
}

static void bugfix_update_ds(VkDevice dev, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c) {
    (void)dev; (void)nc; (void)c;
    bugfixMock.updateCalls++;
    for (uint32_t i = 0; i < nw && i < 2; i++) bugfixMock.lastWriteType[i] = w[i].descriptorType;
}

static void test_merged_bugfix_regressions(void) {
    // 1. fb_cache_insert must defer evicted VkFramebuffer destruction while recording a batch (>8 passes).
    {
        memset(&bugfixMock, 0, sizeof(bugfixMock));
        rn_vk vk;
        init_opt_mock_vk(&vk);
        vk.DestroyFramebuffer = bugfix_destroy_fb;
        lock_record(&vk);
        VkRenderPass rp = (VkRenderPass)(uintptr_t)0x3001;
        rn_vk_image img = {.w = 64, .h = 64, .d = 1, .layers = 1, .levels = 1};
        const rn_vk_image *imgs[1] = {&img};
        const unsigned totalFbs = RN_VK_FB_CACHE_SLOTS + 4;
        for (unsigned i = 1; i <= totalFbs; i++) {
            VkImageView iv = (VkImageView)(uintptr_t)(0x4000 + i);
            VkFramebuffer fb = (VkFramebuffer)(uintptr_t)(0x5000 + i);
            assert(fb_cache_insert(&vk, fb, rp, 64, 64, 1, 1, &iv, imgs) == 1);
        }
        // None of the 4 evicted framebuffers may be destroyed while recordLock is held.
        assert(bugfixMock.destroyedFbs == 0);
        unlock_record(&vk);
        // Once idle and recordLock is released, drain_retired destroys all 4 evicted framebuffers.
        assert(bugfixMock.destroyedFbs == 4);
        fb_cache_clear(&vk);
        assert(bugfixMock.destroyedFbs == totalFbs);
        pthread_mutex_destroy(&vk.slabLock);
        pthread_mutex_destroy(&vk.retireLock);
        pthread_mutex_destroy(&vk.renderPoolLock);
        pthread_mutex_destroy(&vk.submitLock);
        pthread_mutex_destroy(&vk.recordLock);
    }

    // 2. batch_begin_transfer_op must emit a WAR barrier when op2 writes a resource read by op1.
    {
        memset(&bugfixMock, 0, sizeof(bugfixMock));
        rn_vk vk = {.CmdPipelineBarrier = bugfix_pipeline_barrier};
        rn_vk_render_batch b = {.vk = &vk, .cb = (VkCommandBuffer)(uintptr_t)0x10};
        int resA = 0, resB = 0, resC = 0;
        batch_begin_transfer_op(&b, &resA, &resB);
        assert(bugfixMock.barriers == 1); // initial entry into transfer stream
        batch_begin_transfer_op(&b, &resC, &resA); // WAR on resA!
        assert(bugfixMock.barriers == 2); // must emit transfer-to-transfer barrier
    }

    // 3. rn_vk_render_batch_compute_barrier_gpu must NOT clear dirtyGfx or dirtyTransfer.
    {
        memset(&bugfixMock, 0, sizeof(bugfixMock));
        rn_vk vk = {.CmdPipelineBarrier = bugfix_pipeline_barrier};
        rn_vk_render_batch b = {.vk = &vk, .cb = (VkCommandBuffer)(uintptr_t)0x10,
            .count = 1, .dirtyCompute = 1, .dirtyGfx = 1, .dirtyTransfer = 1, .computeNeedsBarrier = 1};
        rn_vk_render_batch_compute_barrier_gpu(&b);
        assert(bugfixMock.barriers == 1);
        assert(b.dirtyCompute == 0 && b.computeNeedsBarrier == 0);
        assert(b.dirtyGfx == 1 && b.dirtyTransfer == 1);
    }

    // 4. batch_export_image must use per-binding descriptor types when shader->dynCount == 1 (isDyn={1,0}).
    {
        memset(&bugfixMock, 0, sizeof(bugfixMock));
        memset(&bounceMock, 0, sizeof(bounceMock));
        memset(&pitchExportMock, 0, sizeof(pitchExportMock));
        rn_vk svk;
        init_slab_mock_vk(&svk);
        svk.CmdPipelineBarrier = bugfix_pipeline_barrier;
        svk.CmdCopyBuffer = bounce_copy_buffer;
        svk.CmdCopyBufferToImage = bounce_buf_to_img;
        svk.CmdCopyImageToBuffer = bounce_img_to_buf;
        svk.UpdateDescriptorSets = bugfix_update_ds;
        svk.CmdBindPipeline = pitch_bind_pipe;
        svk.CmdBindDescriptorSets = pitch_bind_ds;
        svk.CmdPushConstants = pitch_push;
        svk.CmdDispatch = pitch_dispatch;
        svk.maxComputeGroupCount[0] = 65535;
        svk.maxComputeGroupCount[1] = 65535;
        svk.maxComputeGroupCount[2] = 65535;
        slabMock.reqSize = RN_VK_BOUNCE_BYTES;
        slabMock.reqAlign = 4096;
        rn_vk_compute_variant v = {.pipe = (VkPipeline)(uintptr_t)0x8300};
        rn_vk_compute p = {.dsl = (VkDescriptorSetLayout)(uintptr_t)0x8100, .pl = (VkPipelineLayout)(uintptr_t)0x8200,
            .variants = &v, .nvariants = 1, .variantsCap = 1, .dynCount = 1, .isDyn = {1, 0}};
        svk.exportPitcher = &p;
        svk.exportPitchPool = (VkDescriptorPool)(uintptr_t)0x9001;
        svk.exportPitchSets[0] = (VkDescriptorSet)(uintptr_t)0x9100;
        rn_vk_image sim = {.w = 1170, .h = 2532, .d = 1, .layers = 1, .levels = 1, .texel = 4, .format = RN_VK_BGRA8,
            .img = (VkImage)(uintptr_t)0x6100, .initialized = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
            .samples = VK_SAMPLE_COUNT_1_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D};
        const size_t pitch = 4736;
        rn_vk_buffer wbDst = {.buf = (VkBuffer)(uintptr_t)0x5300, .size = pitch * sim.h, .externalHost = 1, .inVram = 0};
        rn_batch_readback rb = {.image = &sim};
        rn_vk_render_batch expBatch = {.vk = &svk, .cb = (VkCommandBuffer)(uintptr_t)0x777, .slot = 0,
            .count = 1, .readback = &rb, .readbackCount = 1};
        assert(batch_export_image(&expBatch, &sim, &wbDst, pitch, 0, 1) == 1);
        assert(bugfixMock.updateCalls == 1);
        assert(bugfixMock.lastWriteType[0] == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC);
        assert(bugfixMock.lastWriteType[1] == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        svk.exportPitcher = NULL;
        svk.exportPitchPool = VK_NULL_HANDLE;
        pthread_mutex_destroy(&svk.retireLock);
        pthread_mutex_destroy(&svk.slabLock);
        pthread_mutex_destroy(&svk.renderPoolLock);
        pthread_mutex_destroy(&svk.submitLock);
    }

    // 5. descCache feedback shortcut must NOT drop pass restart when draw 2 matches draw 0 (not draw 1),
    //    and set0Stages mismatch must prevent cross-pipeline descriptor reuse.
    {
        memset(&batchOptMock, 0, sizeof(batchOptMock));
        memset(&dsDedupMock, 0, sizeof(dsDedupMock));
        memset(&bugfixMock, 0, sizeof(bugfixMock));
        rn_vk vk;
        init_opt_mock_vk(&vk);
        vk.CmdBeginRenderPass = bugfix_begin_rp;
        const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
        const rn_vk_binding vbinds[1] = {{.binding = 0, .kind = RN_VK_UNIFORM_BUFFER, .count = 1}};
        const rn_vk_binding fbinds[1] = {{.binding = 0, .kind = RN_VK_SAMPLED_IMAGE, .count = 1}};
        rn_vk_render_desc desc = {
            .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
            .vbinds = vbinds, .nvbind = 1, .fbinds = fbinds, .nfbind = 1,
            .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
            .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
        };
        rn_vk_render *rp = rn_vk_render_create(&vk, &desc);
        rn_vk_render_desc descUnified = desc;
        descUnified.unified_set0 = 1;
        rn_vk_render *rpUnified = rn_vk_render_create(&vk, &descUnified);
        assert(rp && rpUnified && rp->set0Stages != rpUnified->set0Stages);

        rn_vk_image target = {.w = 64, .h = 64, .d = 1, .layers = 1, .levels = 1, .texel = 4, .format = RN_VK_RGBA8,
            .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .samples = VK_SAMPLE_COUNT_1_BIT,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .img = (VkImage)(uintptr_t)0x6001, .view = (VkImageView)(uintptr_t)0x6002,
            .attachView = (VkImageView)(uintptr_t)0x6002, .singleFramebuffer = (VkFramebuffer)(uintptr_t)0x6003, .initialized = 1, .color = 1};
        rn_vk_image other = {.w = 64, .h = 64, .d = 1, .layers = 1, .levels = 1, .texel = 4, .format = RN_VK_RGBA8,
            .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .samples = VK_SAMPLE_COUNT_1_BIT,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .img = (VkImage)(uintptr_t)0x6011, .view = (VkImageView)(uintptr_t)0x6012,
            .initialized = 1};
        rn_vk_buffer ub = {.buf = (VkBuffer)(uintptr_t)0x7001, .size = 256};
        rn_vk_arg va[1] = {{.buffer = &ub, .offset = 0, .range = 64}};
        rn_vk_arg faSelf[1] = {{.image = &target}};
        rn_vk_arg faOther[1] = {{.image = &other}};
        rn_vk_target tg = {.image = &target};
        // Draw 0: samples target (feedback=1); Draw 1: samples other (feedback=0, restarts after draw 0);
        // Draw 2: matches draw 0 (samples target -> feedback MUST be 1 and MUST restart render pass!).
        rn_vk_draw draws[3] = {
            {.pipe = rp, .vargs = va, .fargs = faSelf, .vertex_count = 3, .instance_count = 1},
            {.pipe = rp, .vargs = va, .fargs = faOther, .vertex_count = 3, .instance_count = 1},
            {.pipe = rp, .vargs = va, .fargs = faSelf, .vertex_count = 3, .instance_count = 1},
        };
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
        assert(batch);
        assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws, 3) == 0);
        // Initial BeginRenderPass + restart before Draw 1 (prevFeedback) + restart before Draw 2 (feedback) = 3.
        assert(bugfixMock.renderPassBegins == 3);

        // Cross-pipeline set0Stages mismatch: rp vs rpUnified must allocate distinct set 0 descriptors.
        batchOptMock.allocSetTotal = 0;
        rn_vk_draw mixed[2] = {
            {.pipe = rp, .vargs = va, .fargs = faOther, .vertex_count = 3, .instance_count = 1},
            {.pipe = rpUnified, .vargs = va, .fargs = faOther, .vertex_count = 3, .instance_count = 1},
        };
        assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, mixed, 2) == 0);
        // Set 0: 2 distinct layouts (non-unified vs unified), Set 1: 1 shared fragment set = 3 total allocated sets.
        assert(batchOptMock.allocSetTotal == 3);

        rn_vk_render_batch_abort(batch);
        rn_vk_render_destroy(&vk, rp);
        rn_vk_render_destroy(&vk, rpUnified);
        fb_cache_clear(&vk);
        pthread_mutex_destroy(&vk.slabLock);
        pthread_mutex_destroy(&vk.retireLock);
        pthread_mutex_destroy(&vk.renderPoolLock);
        pthread_mutex_destroy(&vk.submitLock);
        pthread_mutex_destroy(&vk.recordLock);
    }

    // 6. rn_vk_heap_flush_dirty_images must drain ALL >64 dirty images in one call.
    {
        memset(&bugfixMock, 0, sizeof(bugfixMock));
        rn_vk vk = {.CmdPipelineBarrier = bugfix_pipeline_barrier};
        rn_vk_bindless *bh = rn_vk_bindless_alloc(&vk);
        assert(bh);
        bh->ready = 1;
        rn_vk_image imgs[100];
        memset(imgs, 0, sizeof(imgs));
        for (unsigned i = 0; i < 100; i++) {
            imgs[i].heapSlot = i + 1;
            imgs[i].img = (VkImage)(uintptr_t)(0x8000 + i);
            imgs[i].aspect = VK_IMAGE_ASPECT_COLOR_BIT;
            imgs[i].levels = 1;
            imgs[i].layers = 1;
            rn_vk_heap_image_mark_dirty(&vk, &imgs[i]);
        }
        assert(bh->dirtyImgCount == 100);
        rn_vk_heap_flush_dirty_images(&vk, (VkCommandBuffer)(uintptr_t)0x99);
        assert(bh->dirtyImgCount == 0);
        assert(bugfixMock.barriers >= 2); // 64 + 36 in two chunks
        rn_vk_bindless_destroy(&vk);
    }
}

static void test_big_buf_cache_and_img_mem_pool(void) {
    // 1. 1/8 power-of-two size-class rounding.
    assert(size_class_eighth(0) == 0);
    assert(size_class_eighth(1024) == 1024);
    assert(size_class_eighth(1u << 20) == (1u << 20));
    assert(size_class_eighth((1u << 20) + 1u) == (1u << 20) + (128u << 10));
    assert(size_class_eighth(1000u << 10) == (1u << 20));
    assert(size_class_eighth(20u << 20) == (20u << 20));
    assert(size_class_eighth((19u << 20) + (512u << 10)) == (20u << 20));

    rn_vk svk;
    init_slab_mock_vk(&svk);
    svk.DestroyImage = heap_destroy_img;
    svk.DestroyImageView = heap_destroy_view;

    // 2. Large host buffer pooling (> 512 KiB .. 64 MiB): reuse across same 1/8 bucket zeroes contents.
    slabMock.reqSize = 1u << 20;
    slabMock.reqAlign = 256;
    rn_vk_buffer *b1 = rn_vk_buffer_create(&svk, 1u << 20);
    assert(b1 && !b1->slab && b1->capacity == (1u << 20) && slabMock.mems == 1);
    memset(b1->map, 0xA5, 4096);
    rn_vk_buffer_destroy(&svk, b1);
    assert(svk.bigBufCacheCount == 1 && slabMock.freedMems == 0);

    // 1000 KiB rounds to 1024 KiB -> hits bigBufCache with 0 new AllocateMemory and zeroes buffer.
    rn_vk_buffer *b2 = rn_vk_buffer_create(&svk, 1000u << 10);
    assert(b2 == b1 && b2->size == (1000u << 10) && slabMock.mems == 1 && svk.bigBufCacheCount == 0);
    assert(((const uint8_t *)b2->map)[0] == 0 && ((const uint8_t *)b2->map)[4095] == 0);
    memset(b2->map, 0xa5, buffer_capacity(b2));
    rn_vk_buffer_destroy(&svk, b2);
    const size_t len = (1000u << 10) - 3;
    uint8_t *initial = malloc(len);
    assert(initial);
    memset(initial, 0x39, len);
    b2 = rn_vk_buffer_create_initialized(&svk, len, initial);
    assert(b2 == b1 && b2->size == len && !memcmp(b2->map, initial, len));
    for (size_t i = len; i < buffer_capacity(b2); i++) assert(((uint8_t *)b2->map)[i] == 0);
    free(initial);

    // Destroy again and verify TTL expiry via rn_vk_reclaim_idle().
    rn_vk_buffer_destroy(&svk, b2);
    assert(svk.bigBufCacheCount == 1 && slabMock.freedMems == 0);
    rn_vk_reclaim_idle(&svk, rn_profile_now() + RN_VK_IDLE_STAGE_TTL_NS + 1000ull,
        RN_VK_IDLE_IMAGE_TTL_NS, RN_VK_IDLE_HOST_IMPORT_TTL_NS, RN_VK_IDLE_STAGE_TTL_NS, 0);
    assert(svk.bigBufCacheCount == 0 && slabMock.freedMems == 1);

    // 3. Standalone (> RN_VK_IMG_SLAB_MAX) image VkDeviceMemory pooling via imgMemPool.
    const unsigned memsBeforeImg = slabMock.mems;
    const unsigned freedBeforeImg = slabMock.freedMems;
    rn_vk_image *imA = calloc(1, sizeof(*imA));
    assert(imA);
    imA->img = (VkImage)(uintptr_t)0x1101;
    imA->fmt = VK_FORMAT_B8G8R8A8_UNORM;
    imA->viewType = VK_IMAGE_VIEW_TYPE_2D;
    imA->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    imA->levels = 1;
    imA->layers = 1;
    VkMemoryRequirements mr20 = {.size = 20u << 20, .alignment = 65536, .memoryTypeBits = 0x5};
    assert(prepare_image_storage(&svk, imA, mr20, NULL, 0));
    assert(!imA->slab && imA->mem && imA->memSize == (20u << 20) && slabMock.mems == memsBeforeImg + 1);
    const VkDeviceMemory savedMem = imA->mem;
    image_destroy_now(&svk, imA);
    assert(svk.imgMemPoolCount == 1 && slabMock.freedMems == freedBeforeImg);

    // 19.5 MiB rounds to 20 MiB -> reuses cached VkDeviceMemory without AllocateMemory.
    rn_vk_image *imB = calloc(1, sizeof(*imB));
    assert(imB);
    imB->img = (VkImage)(uintptr_t)0x1102;
    imB->fmt = VK_FORMAT_B8G8R8A8_UNORM;
    imB->viewType = VK_IMAGE_VIEW_TYPE_2D;
    imB->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    imB->levels = 1;
    imB->layers = 1;
    VkMemoryRequirements mr195 = {.size = (19u << 20) + (512u << 10), .alignment = 65536, .memoryTypeBits = 0x5};
    assert(prepare_image_storage(&svk, imB, mr195, NULL, 0));
    assert(imB->mem == savedMem && slabMock.mems == memsBeforeImg + 1 && svk.imgMemPoolCount == 0);
    image_destroy_now(&svk, imB);
    assert(svk.imgMemPoolCount == 1 && slabMock.freedMems == freedBeforeImg);

    // image_cache_purge frees pooled standalone image memory.
    assert(image_cache_purge(&svk) >= 1 && svk.imgMemPoolCount == 0 && slabMock.freedMems == freedBeforeImg + 1);
    memset(&heapImgMock, 0, sizeof(heapImgMock));

    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static struct {
    unsigned beginRpCalls, clearColorCalls, clearDepthCalls, clearAttCalls, copyImgCalls, drawCalls;
    VkRect2D lastRenderArea, lastClearRpArea;
    VkFramebuffer lastBeginFb;
    VkViewport lastViewport;
    VkRect2D lastScissor;
    VkClearRect lastClearRect;
    VkImageAspectFlags lastClearAspect;
    VkImage lastCopySrc, lastCopyDst;
    VkExtent3D lastCopyExtent;
    unsigned fbCount;
    VkImageView lastFbAttachments[4];
    unsigned undefDiscardTargets;
    VkImage trackedTargetImg;
    int rendering;
    unsigned copyBeforeDraw[4], clearsBeforeCopy, clearRpCalls, clearRpsBeforeCopy, pushCalls;
    VkDescriptorImageInfo sampled, stored;
} raMock;

static void ra_descriptors(VkDevice dev, uint32_t count, const VkWriteDescriptorSet *writes,
                           uint32_t nc, const VkCopyDescriptorSet *copies) {
    (void)dev; (void)nc; (void)copies;
    for (unsigned i = 0; i < count; i++) {
        if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) raMock.sampled = writes[i].pImageInfo[0];
        if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) raMock.stored = writes[i].pImageInfo[0];
    }
}
static void ra_push(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl,
                    uint32_t set, uint32_t count, const VkWriteDescriptorSet *writes) {
    (void)cb; (void)pl;
    assert(raMock.rendering && bp == VK_PIPELINE_BIND_POINT_GRAPHICS && set == 1);
    raMock.pushCalls++;
    ra_descriptors(VK_NULL_HANDLE, count, writes, 0, NULL);
}
static void ra_begin_rp(VkCommandBuffer cb, const VkRenderPassBeginInfo *bi, VkSubpassContents c) {
    (void)cb; (void)c;
    assert(!raMock.rendering);
    raMock.rendering = 1;
    raMock.beginRpCalls++;
    if (bi->clearValueCount > 0) {
        raMock.clearRpCalls++;
        raMock.lastClearRpArea = bi->renderArea;
    }
    raMock.lastRenderArea = bi->renderArea;
    raMock.lastBeginFb = bi->framebuffer;
}
static void ra_end_rp(VkCommandBuffer cb) {
    (void)cb;
    assert(raMock.rendering);
    raMock.rendering = 0;
}
static void ra_set_vp(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkViewport *vp) {
    (void)cb; (void)f;
    if (c && vp) raMock.lastViewport = vp[0];
}
static void ra_set_sc(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkRect2D *sc) {
    (void)cb; (void)f;
    if (c && sc) raMock.lastScissor = sc[0];
}
static void ra_clear_color(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearColorValue *v, uint32_t c, const VkImageSubresourceRange *r) {
    (void)cb; (void)img; (void)l; (void)v; (void)c; (void)r;
    raMock.clearColorCalls++;
}
static void ra_clear_depth(VkCommandBuffer cb, VkImage img, VkImageLayout l, const VkClearDepthStencilValue *v, uint32_t c, const VkImageSubresourceRange *r) {
    (void)cb; (void)img; (void)l; (void)v; (void)c; (void)r;
    raMock.clearDepthCalls++;
}
static void ra_clear_attachments(VkCommandBuffer cb, uint32_t ac, const VkClearAttachment *atts, uint32_t rc, const VkClearRect *rects) {
    (void)cb;
    raMock.clearAttCalls++;
    if (ac && atts) raMock.lastClearAspect = atts[0].aspectMask;
    if (rc && rects) raMock.lastClearRect = rects[0];
}
static void ra_copy_image(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t c, const VkImageCopy *r) {
    (void)cb;
    assert(!raMock.rendering && sl == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && dl == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (raMock.copyImgCalls < 4) raMock.copyBeforeDraw[raMock.copyImgCalls] = raMock.drawCalls;
    raMock.clearsBeforeCopy = raMock.clearColorCalls;
    raMock.clearRpsBeforeCopy = raMock.clearRpCalls;
    raMock.copyImgCalls++;
    raMock.lastCopySrc = s;
    raMock.lastCopyDst = d;
    if (c && r) raMock.lastCopyExtent = r[0].extent;
}

static void test_copy_overwrite(void) {
    rn_vk vk;
    init_slab_mock_vk(&vk);
    vk.CmdCopyImageToBuffer = bounce_img_to_buf;
    vk.CmdCopyImage = ra_copy_image;
    vk.CmdFillBuffer = model_fill;
    rn_vk_image src = {.img = (VkImage)(uintptr_t)1, .format = RN_VK_BGRA8, .texel = 4,
        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .samples = VK_SAMPLE_COUNT_1_BIT, .viewType = VK_IMAGE_VIEW_TYPE_3D,
        .w = 4, .h = 2, .d = 2, .levels = 1, .layers = 1, .layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .initialized = 1};
    uint8_t data[128];
    rn_vk_buffer local = {.buf = (VkBuffer)(uintptr_t)&local, .map = data, .deviceLocal = 1};
    mark_buffer_needs_zero(&vk, &local);
    const struct { unsigned h, d, off, row, slice, size, whole; } cases[] = {
        {2, 2, 0, 16, 32, 64, 1}, {1, 1, 0, 64, 0, 16, 1},
        {2, 2, 0, 20, 40, 76, 0}, {2, 2, 0, 16, 48, 80, 0},
        {2, 2, 4, 16, 32, 68, 0}, {2, 2, 0, 16, 32, 65, 0},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        local.size = cases[i].size;
        local.capacity = align_up(local.size, 4);
        memset(data, 0x5c, sizeof(data));
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
        assert(batch && rn_vk_render_batch_copy_image_to_buffer(batch, &src, 0, 0, 0, 0, 0, 4, cases[i].h, cases[i].d,
            &local, cases[i].off, cases[i].row, cases[i].slice) == 1);
        // The mock image copy writes no bytes, isolating the implicit clear.
        assert(!local.needsZero && data[0] == (cases[i].whole ? 0x5c : 0) && data[local.capacity] == 0x5c);
        rn_vk_render_batch_abort(batch);
        assert(local.needsZero && vk.unzeroedBuffers == 1);
    }
    clear_buffer_needs_zero(&vk, &local);
    rn_vk_buffer stage = {.buf = (VkBuffer)(uintptr_t)2, .size = sizeof(data), .inVram = 1};
    rn_vk_image dst = src;
    dst.img = (VkImage)(uintptr_t)3;
    dst.stage = &stage;
    dst.dirty = 1;
    dst.initialized = 0;
    dst.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    for (int fromBuffer = 0; fromBuffer <= 1; fromBuffer++) {
        for (int mode = 0; mode < 5; mode++) {
            unsigned w = mode == 1 ? 3 : 4, d = mode == 2 ? 1 : 2;
            dst.levels = mode == 3 ? 2 : 1;
            dst.surfId = mode == 4 ? 21 : 0;
            slabMock.copies = 0;
            rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
            assert(batch);
            int rc = fromBuffer ? rn_vk_render_batch_copy_buffer_to_image(batch, &local, 0, 16, 32, &dst, 0, 0, 0, 0, 0, w, 2, d) :
                rn_vk_render_batch_copy_image_subresource(batch, &src, 0, 0, 0, 0, 0, &dst, 0, 0, 0, 0, 0, w, 2, d);
            assert(rc == 1 && !dst.dirty && batch->readbackCount == 1);
            assert(slabMock.copies == (unsigned)(fromBuffer + (mode != 0)));
            if (mode == 0 && fromBuffer) {
                vk.QueueSubmit = submit;
                gpu.reject = 1;
                assert(rn_vk_render_batch_finish(batch) == 2);
                gpu.reject = 0;
            } else rn_vk_render_batch_abort(batch);
            assert(dst.dirty && !dst.initialized && dst.layout == VK_IMAGE_LAYOUT_UNDEFINED);
        }
    }
    // A large interior overwrite needs four disjoint strips; a later retry
    // that only reads this image must still upload all of the old pixels.
    src.w = src.h = dst.w = dst.h = 256;
    src.d = dst.d = dst.levels = 1;
    dst.surfId = 0;
    stage.size = 256 * 256 * 4;
    vk.CmdCopyBufferToImage = capture_surface_copies;
    surfaceCopyCount = 0;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch && rn_vk_render_batch_copy_image_subresource(batch, &src, 0, 0, 2, 5, 0,
        &dst, 0, 0, 13, 17, 0, 220, 210, 1) == 1 && surfaceCopyCount == 4);
    unsigned char covered[256][256] = {0};
    for (unsigned i = 0; i < surfaceCopyCount; i++) {
        const VkBufferImageCopy *r = &surfaceCopies[i];
        const unsigned x = r->imageOffset.x, y = r->imageOffset.y;
        assert(r->bufferRowLength == 256 && r->bufferOffset == (y * 256 + x) * 4);
        assert(x + r->imageExtent.width <= 256 && y + r->imageExtent.height <= 256);
        for (unsigned j = y; j < y + r->imageExtent.height; j++)
            for (unsigned k = x; k < x + r->imageExtent.width; k++) covered[j][k]++;
    }
    for (unsigned y = 0; y < 256; y++) for (unsigned x = 0; x < 256; x++)
        assert(covered[y][x] == (x < 13 || x >= 233 || y < 17 || y >= 227));
    rn_vk_render_batch_abort(batch);
    assert(dst.dirty && !dst.initialized && !dst.dirtyEnd && !dst.dirtyRectCount);
    rn_vk_image *one[] = {&dst};
    assert(images_in(&vk, (VkCommandBuffer)(uintptr_t)1, one, 1) && surfaceCopyCount == 1);
    assert(surfaceCopies[0].imageExtent.width == 256 && surfaceCopies[0].imageExtent.height == 256);
    free(dst.dirtyRects);
    batch_pool_clear(&vk);
    destroy_slab_mock_locks(&vk);
}

static void ra_draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    (void)cb; (void)vc; (void)ic; (void)fv; (void)fi;
    raMock.drawCalls++;
}
static void ra_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
                       uint32_t mc, const VkMemoryBarrier *mb, uint32_t bc, const VkBufferMemoryBarrier *bb,
                       uint32_t ic, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)s; (void)d; (void)f; (void)mc; (void)mb; (void)bc; (void)bb;
    for (uint32_t i = 0; i < ic; i++) {
        if (raMock.trackedTargetImg && ib[i].image == raMock.trackedTargetImg &&
            ib[i].oldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
            raMock.undefDiscardTargets++;
    }
}
static VkResult ra_create_fb(VkDevice d, const VkFramebufferCreateInfo *info, const VkAllocationCallbacks *a, VkFramebuffer *o) {
    (void)d; (void)a;
    raMock.fbCount++;
    for (uint32_t i = 0; i < info->attachmentCount && i < 4; i++)
        raMock.lastFbAttachments[i] = info->pAttachments[i];
    *o = (VkFramebuffer)(uintptr_t)(0xB000u + raMock.fbCount);
    return VK_SUCCESS;
}

static void test_render_area_and_clear_sample_scratch(void) {
    memset(&raMock, 0, sizeof(raMock));
    memset(&slabMock, 0, sizeof(slabMock));
    memset(&heapImgMock, 0, sizeof(heapImgMock));
    rn_vk vk;
    init_opt_mock_vk(&vk);
    vk.mp.memoryTypeCount = 3;
    vk.mp.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    vk.mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    vk.mp.memoryTypes[2].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    vk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    vk.GetPhysicalDeviceFormatProperties = heap_fmt_props;
    vk.GetPhysicalDeviceImageFormatProperties = heap_img_fmt_props;
    vk.CreateImage = heap_create_img;
    vk.DestroyImage = heap_destroy_img;
    vk.GetImageMemoryRequirements = slab_img_reqs;
    vk.AllocateMemory = slab_alloc_mem;
    vk.FreeMemory = slab_free_mem;
    vk.BindImageMemory = slab_bind_img;
    vk.CreateImageView = slab_create_view;
    vk.DestroyImageView = heap_destroy_view;
    vk.CreateFramebuffer = ra_create_fb;
    vk.UpdateDescriptorSets = ra_descriptors;
    vk.CmdBeginRenderPass = ra_begin_rp;
    vk.CmdEndRenderPass = ra_end_rp;
    vk.CmdSetViewport = ra_set_vp;
    vk.CmdSetScissor = ra_set_sc;
    vk.CmdClearColorImage = ra_clear_color;
    vk.CmdClearDepthStencilImage = ra_clear_depth;
    vk.CmdClearAttachments = ra_clear_attachments;
    vk.CmdCopyImage = ra_copy_image;
    vk.CmdPipelineBarrier = ra_barrier;
    vk.CmdDraw = ra_draw;
    slabMock.reqSize = 64 * 64 * 4;
    slabMock.reqAlign = 4096;

    // 1. Empty clear pass (nd == 0) with smaller render area preserves outside pixels on color and depth.
    rn_vk_image rt = {.img = (VkImage)(uintptr_t)0xD001, .view = (VkImageView)(uintptr_t)0xE001,
        .format = RN_VK_RGBA8, .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 64, .h = 64, .d = 1, .levels = 1, .layers = 1,
        .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 1,
        .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    rn_vk_image dp = {.img = (VkImage)(uintptr_t)0xD002, .view = (VkImageView)(uintptr_t)0xE002,
        .format = RN_VK_DEPTH32, .fmt = VK_FORMAT_D32_SFLOAT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 64, .h = 64, .d = 1, .levels = 1, .layers = 1,
        .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1,
        .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    raMock.trackedTargetImg = rt.img;
    rn_vk_target emptyTg = {.image = &rt, .clear = 1, .color = {1, 0, 0, 1}, .area_w = 16, .area_h = 20};
    rn_vk_depth_target emptyDp = {.image = &dp, .clear_depth = 1, .depth = 1.0f};
    rn_vk_render_batch *b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &emptyTg, 1, &emptyDp, NULL, NULL, 0) == 0);
    assert(raMock.clearColorCalls == 0 && raMock.clearDepthCalls == 0);
    assert(raMock.beginRpCalls == 2 && raMock.clearAttCalls == 1);
    assert(raMock.lastClearAspect == VK_IMAGE_ASPECT_DEPTH_BIT);
    assert(raMock.lastClearRect.rect.extent.width == 16 && raMock.lastClearRect.rect.extent.height == 20);
    assert(raMock.undefDiscardTargets == 0);
    assert(rt.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    rn_vk_render_batch_abort(b);
    assert(rt.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL && rt.initialized);

    // 2. Render pass (nd > 0) with extra.render_area_w/h clamps renderArea, default viewport/scissor, and suppresses discOld.
    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc pdesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .blend = {[0] = {.write_mask = 15}},
    };
    rn_vk_render *rpPlain = rn_vk_render_create(&vk, &pdesc);
    assert(rpPlain);
    rt.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    raMock.beginRpCalls = 0;
    raMock.undefDiscardTargets = 0;
    rn_vk_target tgPartial = {.image = &rt, .clear = 1, .color = {0, 1, 0, 1}};
    rn_vk_pass_extra exPartial = {.render_area_w = 24, .render_area_h = 30};
    rn_vk_draw drPlain = {.pipe = rpPlain, .vertex_count = 3, .instance_count = 1};
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, &exPartial, &drPlain, 1) == 0);
    assert(raMock.beginRpCalls == 1 && raMock.lastRenderArea.extent.width == 24 && raMock.lastRenderArea.extent.height == 30);
    assert(raMock.lastViewport.width == 24.0f && raMock.lastViewport.height == -30.0f && raMock.lastViewport.y == 30.0f);
    assert(raMock.lastScissor.extent.width == 24 && raMock.lastScissor.extent.height == 30);
    assert(raMock.undefDiscardTargets == 0);
    rn_vk_render_batch_abort(b);

    // 3. Clear-and-sample same color target: pre-clears the real target first,
    // snapshots the cleared image into cached clrScratch, and draws into rt
    // (never redirects away from the clear to expose stale pre-pass pixels).
    rn_vk_binding fbind = {.binding = 0, .kind = RN_VK_SAMPLED_IMAGE, .count = 1};
    rn_vk_render_desc sdesc = pdesc;
    sdesc.nfbind = 1;
    sdesc.fbinds = &fbind;
    rn_vk_render *rpSample = rn_vk_render_create(&vk, &sdesc);
    assert(rpSample);
    rn_vk_arg farg = {.image = &rt};
    rn_vk_draw drSample = {.pipe = rpSample, .fargs = &farg, .vertex_count = 3, .instance_count = 1};
    rt.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    raMock.beginRpCalls = 0;
    raMock.clearRpCalls = 0;
    raMock.clearRpsBeforeCopy = 0;
    raMock.copyImgCalls = 0;
    raMock.clearColorCalls = 0;
    raMock.clearsBeforeCopy = 0;
    raMock.drawCalls = 0;
    raMock.undefDiscardTargets = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, &exPartial, &drSample, 1) == 0);
    assert(vk.clrScratch[0] != NULL);
    rn_vk_image *scratch0 = vk.clrScratch[0];
    assert(raMock.lastBeginFb == rt.singleFramebuffer && raMock.lastFbAttachments[0] != scratch0->view);
    assert(raMock.sampled.imageView == scratch0->view && raMock.sampled.imageLayout == sampled_layout_for(scratch0));
    assert(raMock.copyImgCalls == 1 && raMock.lastCopySrc == rt.img && raMock.lastCopyDst == scratch0->img);
    assert(raMock.beginRpCalls == 2 && raMock.copyBeforeDraw[0] == 0 && raMock.clearRpsBeforeCopy == 1 &&
           raMock.clearsBeforeCopy == 0 && raMock.lastClearRpArea.extent.width == 24 &&
           raMock.lastClearRpArea.extent.height == 30);
    assert(raMock.lastCopyExtent.width == 64 && raMock.lastCopyExtent.height == 64 && raMock.lastCopyExtent.depth == 1);
    assert(raMock.undefDiscardTargets == 0);
    rn_vk_render_batch_abort(b);

    // Second pass with full area reuses the same clrScratch[0] snapshot image.
    const unsigned imgsAfterFirst = heapImgMock.created;
    raMock.copyImgCalls = 0;
    raMock.drawCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, NULL, &drSample, 1) == 0);
    assert(vk.clrScratch[0] == scratch0 && heapImgMock.created == imgsAfterFirst);
    assert(raMock.copyImgCalls == 1 && raMock.lastCopySrc == rt.img && raMock.lastCopyDst == scratch0->img);
    assert(raMock.lastCopyExtent.width == 64 && raMock.lastCopyExtent.height == 64);
    rn_vk_render_batch_abort(b);

    // Discarded cleared+sampled target pre-clears and snapshots before draw 0 without reverse copy.
    rn_vk_target tgDiscard = tgPartial;
    tgDiscard.discard = 1;
    raMock.copyImgCalls = 0;
    raMock.drawCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgDiscard, 1, NULL, NULL, &drSample, 1) == 0);
    assert(raMock.copyImgCalls == 1 && raMock.lastCopySrc == rt.img && raMock.lastCopyDst == scratch0->img);
    rn_vk_render_batch_abort(b);

    // LOAD keeps the framebuffer and redirects the sampled view. A reused
    // descriptor must see a new full-size copy before each overlapping draw.
    const rn_vk_target tgLoad = {.image = &rt};
    rn_vk_draw repeated[] = {drSample, drSample, drSample};
    const VkImageLayout savedLayout = rt.layout, scratchLayout = scratch0->layout;
    const int savedInit = rt.initialized, scratchInit = scratch0->initialized;
    assert(rpSample->pushDescStage < 0 && !rpSample->useDescBuf && raMock.sampled.imageView == scratch0->view);
    raMock.drawCalls = raMock.copyImgCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgLoad, 1, NULL, &exPartial, repeated, 3) == 0);
    assert(raMock.lastBeginFb == rt.singleFramebuffer && raMock.lastBeginFb != scratch0->singleFramebuffer);
    assert(raMock.sampled.imageView == scratch0->view && raMock.sampled.imageLayout == sampled_layout_for(scratch0));
    assert(raMock.copyImgCalls == 3 && raMock.drawCalls == 3 && raMock.lastCopySrc == rt.img && raMock.lastCopyDst == scratch0->img);
    for (unsigned i = 0; i < 3; i++) assert(raMock.copyBeforeDraw[i] == i);
    assert(raMock.lastRenderArea.extent.width == 24 && raMock.lastRenderArea.extent.height == 30);
    assert(raMock.lastCopyExtent.width == 64 && raMock.lastCopyExtent.height == 64 && raMock.lastCopyExtent.depth == 1);
    assert(scratch0->initialized && scratch0->layout == raMock.sampled.imageLayout && farg.image == &rt);
    // Reuse the same snapshot scratch on a subsequent full-area CLEAR self-sample pass.
    // clear_attachments may discard prior contents on the full-area clearPass (1 UNDEFINED),
    // then snapshots the freshly cleared target before draw 0.
    raMock.trackedTargetImg = rt.img;
    raMock.undefDiscardTargets = 0;
    raMock.clearRpCalls = 0;
    raMock.clearRpsBeforeCopy = 0;
    raMock.copyImgCalls = 0;
    raMock.drawCalls = 0;
    assert(rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, NULL, &drSample, 1) == 0);
    assert(raMock.undefDiscardTargets == 1 && raMock.clearRpsBeforeCopy == 1 &&
           raMock.lastClearRpArea.extent.width == 64 && raMock.lastClearRpArea.extent.height == 64);
    assert(raMock.copyImgCalls == 1 && raMock.copyBeforeDraw[0] == 0 &&
           raMock.lastCopySrc == rt.img && raMock.lastCopyDst == scratch0->img);
    assert(raMock.sampled.imageView == scratch0->view && heapImgMock.created == imgsAfterFirst);
    rn_vk_render_batch_abort(b);
    assert(rt.layout == savedLayout && rt.initialized == savedInit);
    assert(scratch0->layout == scratchLayout && scratch0->initialized == scratchInit);

    // Alternate self, unrelated and aliased views. A later first use cannot
    // copy before the preceding draw, even when the descriptors are cached.
    rn_vk_image other = rt, alias = rt;
    other.img = (VkImage)(uintptr_t)0xD005;
    other.view = (VkImageView)(uintptr_t)0xE005;
    alias.base = &rt;
    alias.view = (VkImageView)(uintptr_t)0xE006;
    rn_vk_arg readOther = {.image = &other}, readAlias = {.image = &alias};
    rn_vk_draw mixed[] = {drSample, drSample, drSample, drSample};
    mixed[0].fargs = mixed[2].fargs = &readOther;
    mixed[1].fargs = &readAlias;
    raMock.copyImgCalls = raMock.drawCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgLoad, 1, NULL, NULL, mixed, 1) == 0);
    assert(!raMock.copyImgCalls && raMock.sampled.imageView == other.view);
    raMock.drawCalls = 0;
    assert(rn_vk_render_pass_ex(b, &tgLoad, 1, NULL, NULL, mixed, 4) == 0);
    assert(raMock.copyImgCalls == 2 && raMock.copyBeforeDraw[0] == 1 && raMock.copyBeforeDraw[1] == 3);
    rn_vk_render_batch_abort(b);

    // Storage access still restarts rendering, but only sampled reads use the copy.
    rn_vk_binding storeBind = {.kind = RN_VK_STORAGE_IMAGE, .count = 1};
    rn_vk_render_desc storeDesc = sdesc;
    storeDesc.fbinds = &storeBind;
    rn_vk_render *rpStore = rn_vk_render_create(&vk, &storeDesc);
    assert(rpStore);
    rt.storage = 1;
    rn_vk_draw storeThenSample[] = {drSample, drSample};
    storeThenSample[0].pipe = rpStore;
    raMock.copyImgCalls = raMock.drawCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgLoad, 1, NULL, NULL, storeThenSample, 2) == 0);
    assert(raMock.copyImgCalls == 1 && raMock.copyBeforeDraw[0] == 1);
    assert(raMock.stored.imageView == rt.view && raMock.sampled.imageView == scratch0->view);
    rn_vk_render_batch_abort(b);
    rt.storage = 0;
    rn_vk_render_destroy(&vk, rpStore);

    vk.pushDescriptor = 1;
    vk.maxPushDescriptors = 32;
    vk.CmdPushDescriptorSetKHR = ra_push;
    rn_vk_render *rpPush = rn_vk_render_create(&vk, &sdesc);
    assert(rpPush && rpPush->pushDescStage == 1);
    rn_vk_draw pushed[] = {drSample, drSample};
    pushed[0].pipe = pushed[1].pipe = rpPush;
    raMock.copyImgCalls = raMock.drawCalls = 0;
    raMock.sampled = (VkDescriptorImageInfo){0};
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgLoad, 1, NULL, NULL, pushed, 2) == 0);
    assert(raMock.pushCalls == 2 && raMock.copyImgCalls == 2 && raMock.sampled.imageView == scratch0->view);
    assert(raMock.sampled.imageLayout == scratch0->layout && !raMock.rendering);
    rn_vk_render_batch_abort(b);
    rn_vk_render_destroy(&vk, rpPush);
    vk.pushDescriptor = 0;

    // 4. Uninitialized target in partialArea pass gets full zero-clear once so stale slab VRAM cannot leak outside renderArea.
    rn_vk_image rtUninit = {.img = (VkImage)(uintptr_t)0xD003, .view = (VkImageView)(uintptr_t)0xE003,
        .format = RN_VK_RGBA8, .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 64, .h = 64, .d = 1, .levels = 1, .layers = 1,
        .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 0,
        .layout = VK_IMAGE_LAYOUT_UNDEFINED};
    rn_vk_target tgUninit = {.image = &rtUninit, .clear = 1, .color = {0, 0, 1, 1}};
    raMock.clearColorCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgUninit, 1, NULL, &exPartial, &drPlain, 1) == 0);
    assert(raMock.clearColorCalls == 1 && rtUninit.initialized == 1);
    rn_vk_render_batch_abort(b);

    // 5. An uninitialized image has no prior contents. Clear the actual target
    // before sampling it, never redirect the attachment and read stale VRAM.
    assert(!rtUninit.initialized && rtUninit.layout == VK_IMAGE_LAYOUT_UNDEFINED);
    rn_vk_arg fargUninit = {.image = &rtUninit};
    rn_vk_draw drSampleUninit = {.pipe = rpSample, .fargs = &fargUninit, .vertex_count = 3, .instance_count = 1};
    raMock.copyImgCalls = raMock.drawCalls = raMock.clearColorCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgUninit, 1, NULL, NULL, &drSampleUninit, 1) == 0);
    assert(raMock.lastBeginFb == rtUninit.singleFramebuffer && raMock.sampled.imageView == scratch0->view);
    assert(raMock.copyImgCalls == 1 && raMock.copyBeforeDraw[0] == 0 && raMock.lastCopySrc == rtUninit.img &&
           raMock.lastCopyDst == scratch0->img && raMock.clearsBeforeCopy == 1);
    rn_vk_render_batch_abort(b);
    assert(!rtUninit.initialized && rtUninit.layout == VK_IMAGE_LAYOUT_UNDEFINED);

    // 6. A texture barrier makes the second sample observe the first draw.
    // Each reads its own snapshot, with no end-of-pass copy in reverse.
    rn_vk_draw drBarrierPair[2] = {drSample, drSample};
    drBarrierPair[1].barrier_before = 1;
    raMock.copyImgCalls = raMock.drawCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, NULL, drBarrierPair, 2) == 0);
    assert(raMock.copyImgCalls == 2 && raMock.copyBeforeDraw[0] == 0 && raMock.copyBeforeDraw[1] == 1);
    assert(raMock.lastCopySrc == rt.img && raMock.lastCopyDst == scratch0->img && raMock.lastBeginFb == rt.singleFramebuffer);
    rn_vk_render_batch_abort(b);
    assert(rt.layout == savedLayout && rt.initialized == savedInit);

    // A pre-clear followed by an ordinary background draw only needs one
    // snapshot, after the background and before the overlapping sample.
    rn_vk_draw afterClear[] = {drPlain, drSample};
    raMock.copyImgCalls = raMock.drawCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && !rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, &exPartial, afterClear, 2));
    assert(raMock.copyImgCalls == 1 && raMock.copyBeforeDraw[0] == 1 && raMock.drawCalls == 2);
    assert(raMock.sampled.imageView == scratch0->view && raMock.lastCopySrc == rt.img && raMock.lastCopyDst == scratch0->img);
    rn_vk_render_batch_abort(b);
    assert(rt.layout == savedLayout && rt.initialized == savedInit);

    // 7. Uninitialized private target opened with MTLLoadActionLoad (even full area) gets zero-cleared once.
    rtUninit.initialized = 0;
    rtUninit.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    rn_vk_target tgLoadUninit = {.image = &rtUninit, .clear = 0, .load_dont_care = 0};
    raMock.clearColorCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgLoadUninit, 1, NULL, NULL, &drPlain, 1) == 0);
    assert(raMock.clearColorCalls == 1 && rtUninit.initialized == 1);
    rn_vk_render_batch_abort(b);

    // 8. Uninitialized non-target sampled private texture gets zero-cleared once before sampling.
    rn_vk_image sampledUninit = {.img = (VkImage)(uintptr_t)0xD004, .view = (VkImageView)(uintptr_t)0xE004,
        .format = RN_VK_RGBA8, .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 64, .h = 64, .d = 1, .levels = 1, .layers = 1,
        .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .color = 1, .initialized = 0,
        .layout = VK_IMAGE_LAYOUT_UNDEFINED};
    rn_vk_arg fargSampledUninit = {.image = &sampledUninit};
    rn_vk_draw drReadUninit = {.pipe = rpSample, .fargs = &fargSampledUninit, .vertex_count = 3, .instance_count = 1};
    raMock.clearColorCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, NULL, &drReadUninit, 1) == 0);
    assert(raMock.clearColorCalls == 1 && sampledUninit.initialized == 1);
    rn_vk_render_batch_abort(b);

    // 9. Partial renderArea clamps explicit scissor rects to [0..AW, 0..AH).
    rn_vk_draw drBigScissor = drPlain;
    drBigScissor.has_scissor = 1;
    drBigScissor.scissor[0] = 10; drBigScissor.scissor[1] = 12;
    drBigScissor.scissor[2] = 64; drBigScissor.scissor[3] = 64;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgPartial, 1, NULL, &exPartial, &drBigScissor, 1) == 0);
    assert(raMock.lastScissor.offset.x == 10 && raMock.lastScissor.offset.y == 12);
    assert(raMock.lastScissor.extent.width == 14 && raMock.lastScissor.extent.height == 18);
    rn_vk_render_batch_abort(b);

    // 10. Non-surface (surfId == 0) private image hitting vk->imageCache must reset initialized/layout/hostStale/gpudirty
    //     so stale VRAM from a dead texture is never treated as live content by partialArea or clrScratch.
    vk.cacheBytesLimit = 16u << 20;
    vk.cacheStageLimit = 16u << 20;
    rn_vk_image *priv1 = rn_vk_image_create_private_swizzle(&vk, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D, NULL);
    assert(priv1 && !priv1->stage);
    priv1->initialized = 1;
    priv1->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    priv1->gpudirty = 1;
    atomic_store_explicit(&priv1->hostStale, 1, memory_order_release);
    rn_vk_image_destroy(&vk, priv1);
    rn_vk_image *priv2 = rn_vk_image_create_private_swizzle(&vk, RN_VK_RGBA8, 64, 64, 1, 1, 1, 1, RN_IMAGE_2D, NULL);
    assert(priv2 == priv1);
    assert(priv2->initialized == 0 && priv2->layout == VK_IMAGE_LAYOUT_UNDEFINED);
    assert(priv2->gpudirty == 0 && atomic_load_explicit(&priv2->hostStale, memory_order_acquire) == 0);
    rn_vk_target tgPriv = {.image = priv2, .clear = 1, .color = {0, 0, 0, 0}};
    rn_vk_arg fargPriv = {.image = priv2};
    rn_vk_draw drSamplePriv = {.pipe = rpSample, .fargs = &fargPriv, .vertex_count = 3, .instance_count = 1};
    raMock.copyImgCalls = 0;
    raMock.clearColorCalls = 0;
    b = rn_vk_render_batch_begin(&vk);
    assert(b && rn_vk_render_pass_ex(b, &tgPriv, 1, NULL, &exPartial, &drSamplePriv, 1) == 0);
    assert(raMock.clearColorCalls == 1 && priv2->initialized == 1);
    assert(raMock.copyImgCalls == 1 && raMock.clearsBeforeCopy == 1 && raMock.lastCopySrc == priv2->img &&
           raMock.lastCopyDst == scratch0->img && raMock.lastBeginFb == priv2->singleFramebuffer);
    rn_vk_render_batch_abort(b);
    assert(!priv2->initialized && priv2->layout == VK_IMAGE_LAYOUT_UNDEFINED);
    image_destroy_now(&vk, priv2);
    for (unsigned i = 0; i < RN_VK_IMAGE_CACHE_COUNT; i++) {
        if (vk.imageCache[i]) { image_destroy_now(&vk, vk.imageCache[i]); vk.imageCache[i] = NULL; }
    }

    // A failed deferred retirement must leave the cell in place. Its old
    // image can still be referenced by a recorded draw or submitted batch.
    rn_vk_image shape = rt;
    for (unsigned i = 1; i < 8; i++) {
        shape.w = 64 - i;
        assert(scratch_for_color_target(&vk, &shape, NULL, 0) == vk.clrScratch[i] && vk.clrScratch[i]);
    }
    const unsigned destroyed = heapImgMock.destroyed;
    const int retireInit = vk.retireInit;
    vk.retireInit = 0;
    shape.w = 32;
    assert(!scratch_for_color_target(&vk, &shape, NULL, 0));
    assert(vk.clrScratch[0] == scratch0 && vk.clrScratchNext == 0 && heapImgMock.destroyed == destroyed + 1);
    vk.retireInit = retireInit;
    assert(scratch_for_color_target(&vk, &rt, NULL, 0) == scratch0);

    // A rejected submit must roll back both layouts before the next recording.
    b = rn_vk_render_batch_begin_async(&vk);
    assert(b && !rn_vk_render_pass(b, &tgLoad, 1, &drSample, 1));
    gpu.reject = 1;
    assert(rn_vk_render_batch_submit(b) != 0);
    gpu.reject = 0;
    assert(!vk.frameSlots && rt.layout == savedLayout && rt.initialized == savedInit);
    assert(scratch0->layout == scratchLayout && scratch0->initialized == scratchInit);

    // Two submissions share one snapshot on the same queue. Evict it during
    // the second recording and complete only the first fence initially.
    rn_vk_render_batch *first = rn_vk_render_batch_begin_async(&vk);
    assert(first && !rn_vk_render_pass(first, &tgLoad, 1, &drSample, 1));
    assert(raMock.sampled.imageView == scratch0->view && !rn_vk_render_batch_submit(first));
    rn_vk_render_batch *second = rn_vk_render_batch_begin_async(&vk);
    assert(second && !rn_vk_render_pass(second, &tgLoad, 1, &drSample, 1));
    assert(raMock.sampled.imageView == scratch0->view);
    rn_vk_image *replacement = scratch_for_color_target(&vk, &shape, NULL, 0);
    assert(replacement && vk.clrScratch[0] == replacement && replacement != scratch0);
    assert(!rn_vk_render_batch_submit(second));
    signal_fence(fence_id(first->fence));
    assert(!rn_vk_render_batch_retire(first));
    assert(heapImgMock.destroyed == destroyed + 1 && vk.retiredHead && vk.retiredHead->image == scratch0);
    signal_fence(fence_id(second->fence));
    assert(!rn_vk_render_batch_retire(second));
    assert(heapImgMock.destroyed == destroyed + 2 && !vk.retiredHead && !vk.frameSlots);

    if (rtUninit.singleFramebuffer) vk.DestroyFramebuffer(vk.dev, rtUninit.singleFramebuffer, NULL);
    for (unsigned i = 0; i < 8; i++) {
        if (vk.clrScratch[i]) {
            image_destroy_now(&vk, vk.clrScratch[i]);
            vk.clrScratch[i] = NULL;
        }
    }
    if (rt.clearFramebuffer) vk.DestroyFramebuffer(vk.dev, rt.clearFramebuffer, NULL);
    if (rt.clearPass) vk.DestroyRenderPass(vk.dev, rt.clearPass, NULL);
    if (rt.singleFramebuffer) vk.DestroyFramebuffer(vk.dev, rt.singleFramebuffer, NULL);
    if (dp.clearFramebuffer) vk.DestroyFramebuffer(vk.dev, dp.clearFramebuffer, NULL);
    if (dp.clearPass) vk.DestroyRenderPass(vk.dev, dp.clearPass, NULL);
    rn_vk_render_destroy(&vk, rpPlain);
    rn_vk_render_destroy(&vk, rpSample);
    fb_cache_clear(&vk);
    slab_purge_empty(&vk, 0, 0);
    img_mem_pool_purge(&vk);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static unsigned p1_heap_bind_set2_calls;
static unsigned p1_heap_barriers;
static void p1_heap_bind_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl,
                            uint32_t firstSet, uint32_t count, const VkDescriptorSet *sets,
                            uint32_t dynCount, const uint32_t *dynOffs) {
    (void)cb; (void)bp; (void)pl; (void)sets; (void)dynCount; (void)dynOffs;
    if (firstSet == 2 && count == 1) p1_heap_bind_set2_calls++;
}
static void p1_heap_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d,
                            VkDependencyFlags f, uint32_t nm, const VkMemoryBarrier *mb,
                            uint32_t nb, const VkBufferMemoryBarrier *bb,
                            uint32_t ni, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)s; (void)d; (void)f; (void)nm; (void)mb; (void)nb; (void)bb; (void)ni; (void)ib;
    p1_heap_barriers++;
}

static uint32_t desktopPush[4][64];
static unsigned desktopPushCount, desktopHeapBinds;
static void desktop_push(VkCommandBuffer cb, VkPipelineLayout pl, VkShaderStageFlags stages,
                         uint32_t offset, uint32_t size, const void *data) {
    (void)cb; (void)pl;
    assert(stages == VK_SHADER_STAGE_ALL_GRAPHICS && !offset && size == 180 && desktopPushCount < 4);
    memcpy(desktopPush[desktopPushCount++], data, size);
}
static void desktop_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl,
                         uint32_t first, uint32_t count, const VkDescriptorSet *sets, uint32_t nd, const uint32_t *dyn) {
    (void)cb; (void)pl; (void)dyn;
    assert(bp == VK_PIPELINE_BIND_POINT_GRAPHICS && count == 1 && !nd && first <= 2);
    if (first == 1) { assert(sets[0] == (VkDescriptorSet)(uintptr_t)902); desktopHeapBinds++; }
    if (first == 2) assert(sets[0] == (VkDescriptorSet)(uintptr_t)904);
}
static uint64_t desktop_u64(unsigned draw, unsigned off) {
    uint64_t value;
    memcpy(&value, &desktopPush[draw][off / 4], sizeof(value));
    return value;
}

static void identity_texture_push(VkCommandBuffer cb, VkPipelineLayout pl, VkShaderStageFlags stages,
                                  uint32_t offset, uint32_t size, const void *data) {
    (void)cb; (void)pl;
    assert(stages == VK_SHADER_STAGE_ALL_GRAPHICS && !offset && size == 16 * sizeof(uint64_t));
    for (unsigned i = 0; i < 16; i++) {
        uint64_t id;
        memcpy(&id, (const uint8_t *)data + i * sizeof(id), sizeof(id));
        assert(id == (0x226ull << 32 | 8));
    }
}

static void test_identity_desktop_draw(void) {
    rn_vk vk;
    init_dedup_render_vk(&vk);
    memset(&raMock, 0, sizeof(raMock));
    desktopPushCount = desktopHeapBinds = 0;
    vk.CmdPushConstants = desktop_push;
    vk.CmdBindDescriptorSets = desktop_bind;
    vk.CmdPipelineBarrier = ra_barrier;
    vk.CmdCopyImage = ra_copy_image;
    vk.CmdDraw = ra_draw;
    vk.CmdBeginRenderPass = ra_begin_rp;
    vk.CmdEndRenderPass = ra_end_rp;
    vk.UpdateDescriptorSets = ra_descriptors;
    rn_vk_set_identity_domain(&vk, 1, 2, 3, 7, 65536, 4000, 256);
    rn_vk_buffer zeros = {.address = 0x300000000ull, .size = 65536};
    rn_vk_bindless heap = {.ready = 1, .identityMode = 1, .sinkBuf = &zeros,
        .dsl = (VkDescriptorSetLayout)(uintptr_t)901, .set = (VkDescriptorSet)(uintptr_t)902,
        .secondPlaneDsl = (VkDescriptorSetLayout)(uintptr_t)903, .secondPlaneSet = (VkDescriptorSet)(uintptr_t)904,
        .imageCap = 65536, .nextImageSlot = 9};
    assert(!pthread_mutex_init(&heap.lock, NULL));
    vk.bindless = &heap;
    rn_vk_image target = {.img = (VkImage)(uintptr_t)12, .view = (VkImageView)(uintptr_t)112,
        .format = RN_VK_BGRA8, .fmt = VK_FORMAT_B8G8R8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 1920, .h = 1080, .d = 1, .layers = 1, .levels = 1,
        .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1, .color = 1,
        .layout = VK_IMAGE_LAYOUT_GENERAL, .heapSlot = 7, .heapWord = 0x226};
    rn_vk_image src = target, snapshot = target;
    src.img = (VkImage)(uintptr_t)13; src.view = (VkImageView)(uintptr_t)113; src.heapSlot = 8;
    snapshot.img = (VkImage)(uintptr_t)14; snapshot.view = (VkImageView)(uintptr_t)114;
    snapshot.heapSlot = snapshot.heapWord = 0;
    vk.clrScratch[0] = &snapshot;
    // ViewportToNDC + GPUPass, with the 180-byte placement observed in WindowServer.
    const rn_vk_push_field vs[] = {
        {RN_PUSH_SLOT_GUEST_BASE, 0, 0, 8}, {RN_PUSH_SLOT_GUEST_BASE, 8, 1, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 16, 2, 8}, {RN_PUSH_ZERO_ADDR, 24, 0, 8},
        {RN_PUSH_SLOT_BOUNDS, 32, 0, 8}, {RN_PUSH_SLOT_BOUNDS, 64, 1, 8},
    };
    const rn_vk_push_field fs[] = {
        {RN_PUSH_SLOT_GUEST_BASE, 72, 0x10000, 8}, {RN_PUSH_SLOT_GUEST_BASE, 80, 0x10001, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 88, 0x10002, 8}, {RN_PUSH_SLOT_GUEST_BASE, 96, 0x10003, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 104, 0x10004, 8}, {RN_PUSH_SLOT_GUEST_BASE, 112, 0x10005, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 120, 0x1010000, 8}, {RN_PUSH_SLOT_GUEST_BASE, 128, 0x1010001, 8},
        {RN_PUSH_SLOT_GUEST_BASE, 136, 0x2010000, 8}, {RN_PUSH_CONSTEXPR_SAMPLER, 144, 1, 4},
        {RN_PUSH_TEXTURE_SIZE, 148, 0x1010000, 4},
    };
    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    const rn_vk_render_desc desc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3, .samples = 1,
        .unified_set0 = 1, .uses_heap = 1, .blend = {[0] = {.write_mask = 15}},
        .vs_push_bytes = 180, .fs_push_bytes = 180,
        .nvs_push_fields = sizeof(vs)/sizeof(*vs), .vs_push_fields = vs,
        .nfs_push_fields = sizeof(fs)/sizeof(*fs), .fs_push_fields = fs,
    };
    rn_vk_render *pipe = rn_vk_render_create(&vk, &desc);
    assert(pipe && pipe->npushSlots[0] == 3 && pipe->npushSlots[1] == 9);
    rn_vk_buffer arena = {.address = 0x500000000ull, .size = RN_VK_UPLOAD_ARENA_BYTES};
    rn_vk_buffer buf = {.address = 0x600000000ull, .size = 4096};
    rn_vk_sampler smp = {.heapSlot = 2, .heapWord = 0x45};
    const rn_vk_arg vert[] = {{.buffer = &arena, .offset = 512, .push_local = 1, .range = 32},
        {.buffer = &buf, .offset = 128}, {.buffer = &arena, .offset = 768, .push_local = 1, .range = 64}};
    rn_vk_arg frag[9] = {[0] = {.buffer = &buf, .offset = 64}, [6] = {.image = &src}, [8] = {.sampler = &smp}};
    rn_vk_arg overlap[9]; memcpy(overlap, frag, sizeof(frag)); overlap[6].image = &target;
    rn_vk_arg nilVert[3]; memcpy(nilVert, vert, sizeof(vert));
    nilVert[1] = (rn_vk_arg){.buffer = &zeros, .push_local = 1};
    const rn_vk_target tg = {.image = &target};
    rn_vk_draw draws[3] = {{.pipe = pipe, .vertex_count = 3, .instance_count = 1, .vpush_args = vert, .fpush_args = frag}};
    draws[1] = draws[2] = draws[0]; draws[1].fpush_args = overlap; draws[2].vpush_args = nilVert;
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&vk);
    assert(batch && !rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws, 3));
    // The middle draw samples its target. Both boundaries restart rendering
    // and invalidate the cached heap binding, so each pass needs set 1.
    assert(desktopPushCount == 3 && desktopHeapBinds == 3 && raMock.drawCalls == 3);
    assert(desktop_u64(0, 0) == arena.address + 512 - (1ull << 31));
    assert(desktop_u64(0, 8) == buf.address + 128 - (1ull << 31));
    assert(desktop_u64(0, 24) == zeros.address && desktop_u64(0, 72) == buf.address + 64 - (1ull << 31));
    assert(desktop_u64(0, 120) == (0x226ull << 32 | 8) && !desktop_u64(0, 128));
    assert(desktop_u64(0, 136) == (0x45ull << 32 | 2) && desktopPush[0][36] == 1);
    assert(desktopPush[0][37] == (1080u << 16 | 1920u) && !desktopPush[0][44]);
    assert(desktopPush[0][8] == 0 && desktopPush[0][9] == 32);
    assert(desktopPush[0][16] == 128 && desktopPush[0][17] == 4096 && !desktop_u64(2, 64));
    assert(raMock.copyImgCalls == 1 && raMock.copyBeforeDraw[0] == 1);
    assert(raMock.lastCopySrc == target.img && raMock.lastCopyDst == snapshot.img);
    assert(raMock.sampled.imageView == snapshot.view && raMock.sampled.imageLayout == VK_IMAGE_LAYOUT_GENERAL);
    assert(snapshot.heapSlot == 9 && desktop_u64(1, 120) == (0x226ull << 32 | 9));
    assert(desktop_u64(2, 120) == desktop_u64(0, 120) && overlap[6].image == &target && target.heapSlot == 7);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&vk, pipe);

    // A reused set 0 does not cache the vertex texture IDs or their input tracking.
    const rn_vk_binding uniform = {.kind = RN_VK_UNIFORM_BUFFER, .count = 1};
    rn_vk_push_field fields[16];
    rn_vk_arg textures[16];
    for (unsigned i = 0; i < 16; i++) {
        fields[i] = (rn_vk_push_field){RN_PUSH_SLOT_GUEST_BASE, i * 8, 0x1000000u | i, 8};
        textures[i] = (rn_vk_arg){.image = &src};
    }
    rn_vk_render_desc mixed = desc;
    mixed.nvbind = 1; mixed.vbinds = &uniform;
    mixed.vs_push_bytes = 128; mixed.fs_push_bytes = 0;
    mixed.nvs_push_fields = 16; mixed.vs_push_fields = fields;
    mixed.nfs_push_fields = 0; mixed.fs_push_fields = NULL;
    pipe = rn_vk_render_create(&vk, &mixed);
    assert(pipe && pipe->npushSlots[0] == 16);
    vk.CmdPushConstants = identity_texture_push;
    vk.CmdBindDescriptorSets = t1_noop_bind_ds;
    const rn_vk_arg uniformArg = {.buffer = &buf};
    rn_vk_draw repeated[4];
    for (unsigned i = 0; i < 4; i++)
        repeated[i] = (rn_vk_draw){.pipe = pipe, .vertex_count = 3, .instance_count = 1,
            .vargs = &uniformArg, .vpush_args = textures};
    batch = rn_vk_render_batch_begin(&vk);
    assert(batch && !rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, repeated, 4));
    assert(vk.passStageReused[6] && vk.passImgCap >= 1 + 4 * 16 && raMock.drawCalls == 7);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&vk, pipe);

    // Never cache a nonzero resource ID without writing its sampled descriptor.
    rn_vk_image missing = src;
    missing.heapSlot = 0; missing.view = VK_NULL_HANDLE;
    const uint32_t next = heap.nextImageSlot;
    assert(!rn_vk_heap_register_image(&vk, &missing, missing.heapWord));
    assert(!missing.heapSlot && heap.nextImageSlot == next && !missing.heapDirtyQueued);
    missing.view = src.view;
    assert(rn_vk_heap_register_image(&vk, &missing, missing.heapWord) == (0x226ull << 32 | next));
    assert(raMock.sampled.imageView == src.view);

    // Identity-domain pipelines and zero-binding pipelines must never mix descriptor buffers.
    vk.descriptorBuffer = 1;
    vk.bufferDeviceAddress = 1;
    vk.GetBufferDeviceAddress = (PFN_vkGetBufferDeviceAddress)(uintptr_t)1;
    vk.descBufSizes.uniformBuffer = 16;
    vk.descBufSizes.sampler = 16;
    assert(!rn_vk_descbuf_render_eligible(&vk, &mixed, 0, 0));
    assert(!rn_vk_descbuf_render_eligible(&vk, &desc, 0, 0));
    vk.identityDomainEnabled = 0;
    assert(!rn_vk_descbuf_render_eligible(&vk, &desc, 0, 0));
    assert(rn_vk_descbuf_render_eligible(&vk, &mixed, 0, 0));
    vk.identityDomainEnabled = 1;

    // StencilBit defaults to >= 8 (keep every fragment) and TextureLevelBase carries the slot index.
    {
        uint8_t pushOut[16] = {0};
        const rn_vk_push_field extraFields[2] = {
            {RN_PUSH_STENCIL_BIT, 0, 0, 4},
            {RN_PUSH_TEXTURE_LEVEL_BASE, 4, (1u << 24) | (1u << 16) | 0u, 4},
        };
        rn_vk_push_slot extraSlots[RN_VK_MAX_PUSH_SLOTS];
        const unsigned nExtraSlots = rn_vk_collect_push_slots(2, extraFields, extraSlots, RN_VK_MAX_PUSH_SLOTS);
        assert(nExtraSlots == 1 && extraSlots[0].slot_class == 1u && extraSlots[0].stage == 1u && extraSlots[0].slot_index == 0u);
        const rn_vk_arg extraArg = {.image = &src};
        rn_vk_fill_push_fields_ex(&vk, pushOut, sizeof(pushOut), 2, extraFields, 0, NULL,
                                  extraSlots, nExtraSlots, &extraArg,
                                  NULL, NULL, NULL, NULL, NULL, NULL, 2,
                                  NULL, NULL, 0, 0, 1, 1, 1);
        uint32_t stencilBit = 0, levelBase = 0;
        memcpy(&stencilBit, pushOut + 0, 4);
        memcpy(&levelBase, pushOut + 4, 4);
        assert(stencilBit >= 8u);
        assert(levelBase == src.heapSlot);
    }
    free(heap.dirtyImgs);
    pthread_mutex_destroy(&heap.lock);
    pthread_mutex_destroy(&vk.slabLock);
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
}

static void test_phase1_bindless_dedup_and_clean_heap_barrier(void) {
    p1_heap_bind_set2_calls = 0;
    p1_heap_barriers = 0;
    rn_vk svk;
    init_dedup_render_vk(&svk);
    svk.CmdBindDescriptorSets = p1_heap_bind_ds;
    svk.CmdPipelineBarrier = p1_heap_barrier;

    rn_vk_bindless bh;
    memset(&bh, 0, sizeof(bh));
    assert(!pthread_mutex_init(&bh.lock, NULL));
    bh.ready = 1;
    bh.dsl = (VkDescriptorSetLayout)(uintptr_t)901;
    bh.set = (VkDescriptorSet)(uintptr_t)902;
    svk.bindless = &bh;

    rn_vk_image c0 = {.img = (VkImage)(uintptr_t)12, .view = (VkImageView)(uintptr_t)112, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    rn_vk_image heapImg = {.img = (VkImage)(uintptr_t)13, .view = (VkImageView)(uintptr_t)113, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_GENERAL, .heapSlot = 7};

    // O(1) heapDirtyQueued deduplicates repeated marks and clears cleanly on flush.
    rn_vk_heap_image_mark_dirty(&svk, &heapImg);
    rn_vk_heap_image_mark_dirty(&svk, &heapImg);
    assert(bh.dirtyImgCount == 1 && heapImg.heapDirtyQueued == 1);

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc rdesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .uses_heap = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp = rn_vk_render_create(&svk, &rdesc);
    assert(rp && rp->usesHeap);
    const rn_vk_target tg = {.image = &c0};
    const rn_vk_draw draws[3] = {
        {.pipe = rp, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp, .vertex_count = 3, .instance_count = 1},
    };
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws, 3) == 0);
    // heapImg was already initialized & GENERAL, so flush must emit 0 barriers and Set 2 must bind only once across 3 draws.
    assert(bh.dirtyImgCount == 0 && heapImg.heapDirtyQueued == 0);
    assert(p1_heap_barriers == 0);
    assert(p1_heap_bind_set2_calls == 1);

    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, rp);
    free(bh.dirtyImgs);
    pthread_mutex_destroy(&bh.lock);
    svk.bindless = NULL;
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static unsigned p2a_clamp_calls, p2a_poly_calls, p2a_prov_calls, p2a_cp_calls;
static VkBool32 p2a_last_clamp;
static VkPolygonMode p2a_last_poly;
static VkProvokingVertexModeEXT p2a_last_prov;
static uint32_t p2a_last_cp;
static void p2a_set_clamp(VkCommandBuffer cb, VkBool32 en) { (void)cb; p2a_clamp_calls++; p2a_last_clamp = en; }
static void p2a_set_poly(VkCommandBuffer cb, VkPolygonMode m) { (void)cb; p2a_poly_calls++; p2a_last_poly = m; }
static void p2a_set_prov(VkCommandBuffer cb, VkProvokingVertexModeEXT m) { (void)cb; p2a_prov_calls++; p2a_last_prov = m; }
static void p2a_set_cp(VkCommandBuffer cb, uint32_t cp) { (void)cb; p2a_cp_calls++; p2a_last_cp = cp; }
static void p2a_noop_cull(VkCommandBuffer cb, VkCullModeFlags m) { (void)cb; (void)m; }
static void p2a_noop_face(VkCommandBuffer cb, VkFrontFace f) { (void)cb; (void)f; }
static void p2a_noop_topo(VkCommandBuffer cb, VkPrimitiveTopology t) { (void)cb; (void)t; }
static void p2a_noop_bool(VkCommandBuffer cb, VkBool32 b) { (void)cb; (void)b; }
static void p2a_noop_cmp(VkCommandBuffer cb, VkCompareOp op) { (void)cb; (void)op; }
static void p2a_noop_st_op(VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp a, VkStencilOp b, VkStencilOp c, VkCompareOp d) {
    (void)cb; (void)f; (void)a; (void)b; (void)c; (void)d;
}
static void p2a_noop_st_mask(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t m) { (void)cb; (void)f; (void)m; }
static void p2a_noop_push(VkCommandBuffer cb, VkPipelineLayout pl, VkShaderStageFlags s, uint32_t o, uint32_t sz, const void *p) {
    (void)cb; (void)pl; (void)s; (void)o; (void)sz; (void)p;
}

static void test_phase2a_eds3_and_patch_cp_dynamic_state(void) {
    p2a_clamp_calls = p2a_poly_calls = p2a_prov_calls = p2a_cp_calls = 0;
    rn_vk svk;
    init_dedup_render_vk(&svk);
    svk.eds = 1;
    svk.eds2 = 1;
    svk.eds2PatchControlPoints = 1;
    svk.eds3 = 1;
    svk.depthClamp = VK_TRUE;
    svk.fillModeNonSolid = VK_TRUE;
    svk.provokingVertexLast = VK_TRUE;
    svk.tessellationShader = VK_TRUE;
    svk.dynamicRenderState = 1;
    svk.dynamicPrimRestart = 1;
    svk.dynamicDepthClamp = 1;
    svk.dynamicPolygonMode = 1;
    svk.dynamicProvokingVertex = 1;
    svk.dynamicPatchControlPoints = 1;
    svk.CmdSetCullModeEXT = p2a_noop_cull;
    svk.CmdSetFrontFaceEXT = p2a_noop_face;
    svk.CmdSetPrimitiveTopologyEXT = p2a_noop_topo;
    svk.CmdSetDepthTestEnableEXT = p2a_noop_bool;
    svk.CmdSetDepthWriteEnableEXT = p2a_noop_bool;
    svk.CmdSetDepthCompareOpEXT = p2a_noop_cmp;
    svk.CmdSetStencilTestEnableEXT = p2a_noop_bool;
    svk.CmdSetStencilOpEXT = p2a_noop_st_op;
    svk.CmdSetStencilCompareMask = p2a_noop_st_mask;
    svk.CmdSetStencilWriteMask = p2a_noop_st_mask;
    svk.CmdSetPrimitiveRestartEnableEXT = p2a_noop_bool;
    svk.CmdSetDepthClampEnableEXT = p2a_set_clamp;
    svk.CmdSetPolygonModeEXT = p2a_set_poly;
    svk.CmdSetProvokingVertexModeEXT = p2a_set_prov;
    svk.CmdSetPatchControlPointsEXT = p2a_set_cp;
    svk.CmdPushConstants = p2a_noop_push;

    assert(rn_vk_supports_dynamic_depth_clamp(&svk));
    assert(rn_vk_supports_dynamic_polygon_mode(&svk));
    assert(rn_vk_supports_dynamic_provoking_vertex(&svk));
    assert(rn_vk_supports_dynamic_patch_control_points(&svk));

    rn_vk_image c0 = {.img = (VkImage)(uintptr_t)20, .view = (VkImageView)(uintptr_t)120, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc rdesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv),
        .tcs = dummySpv, .tcs_bytes = sizeof(dummySpv),
        .tes = dummySpv, .tes_bytes = sizeof(dummySpv),
        .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .dynamic_state = 1, .patch_control_points = 3,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp = rn_vk_render_create(&svk, &rdesc);
    assert(rp && rp->dynamicDepthClamp && rp->dynamicPolygonMode && rp->dynamicProvokingVertex && rp->dynamicPatchControlPoints);
    const rn_vk_target tg = {.image = &c0};
    const rn_vk_draw draws[3] = {
        {.pipe = rp, .vertex_count = 3, .instance_count = 1, .has_dyn_state = 1,
         .dyn_depth_clamp = 0, .dyn_polygon_line = 0, .dyn_provoking_last = 0, .dyn_patch_control_points = 3},
        {.pipe = rp, .vertex_count = 3, .instance_count = 1, .has_dyn_state = 1,
         .dyn_depth_clamp = 0, .dyn_polygon_line = 0, .dyn_provoking_last = 0, .dyn_patch_control_points = 3},
        {.pipe = rp, .vertex_count = 4, .instance_count = 1, .has_dyn_state = 1,
         .dyn_depth_clamp = 1, .dyn_polygon_line = 1, .dyn_provoking_last = 1, .dyn_patch_control_points = 4},
    };
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws, 3) == 0);
    // Draw 0 sets initial state, Draw 1 deduplicates, Draw 2 flips all four states -> exactly 2 calls each.
    assert(p2a_clamp_calls == 2 && p2a_last_clamp == VK_TRUE);
    assert(p2a_poly_calls == 2 && p2a_last_poly == VK_POLYGON_MODE_LINE);
    assert(p2a_prov_calls == 2 && p2a_last_prov == VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT);
    assert(p2a_cp_calls == 2 && p2a_last_cp == 4u);
    rn_vk_render_batch_abort(batch);

    // Metal tessellation pipelines translated by rn-air2spirv compile with IA patch_control_points = 1
    // and pass dyn_patch_control_points = 0 so Vulkan IA stays at 1 (matching vkCmdDraw(patchCount)).
    p2a_cp_calls = 0; p2a_last_cp = 0;
    rn_vk_render_desc rdesc1 = rdesc;
    rdesc1.patch_control_points = 1;
    rn_vk_render *rp1 = rn_vk_render_create(&svk, &rdesc1);
    assert(rp1 && rp1->dynamicPatchControlPoints && rp1->patchControlPoints == 1u);
    const rn_vk_draw draws1[2] = {
        {.pipe = rp1, .vertex_count = 4, .instance_count = 1, .has_dyn_state = 1, .dyn_patch_control_points = 0},
        {.pipe = rp1, .vertex_count = 4, .instance_count = 1, .has_dyn_state = 1, .dyn_patch_control_points = 0},
    };
    rn_vk_render_batch *batch1 = rn_vk_render_batch_begin(&svk);
    assert(batch1 && rn_vk_render_pass_ex(batch1, &tg, 1, NULL, NULL, draws1, 2) == 0);
    assert(p2a_cp_calls == 1 && p2a_last_cp == 1u);
    rn_vk_render_batch_abort(batch1);
    rn_vk_render_destroy(&svk, rp1);

    rn_vk_render_destroy(&svk, rp);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static struct {
    unsigned createRpCalls, createRp2Calls, createFbCalls, createGpCalls;
    unsigned beginRpCalls, endRpCalls, beginDynCalls, endDynCalls, resolveImgCalls;
    VkExtent3D resolveExtent;
    VkExtent2D resolveDepthExtent;
    unsigned setLocCalls;
    uint32_t lastLocCount;
    uint32_t lastLocs[8];
    VkRenderPass lastGpRp;
    int lastGpHasPrci, lastGpHasLoc;
    uint32_t lastGpColorCount;
    VkFormat lastGpDepthFmt, lastGpStencilFmt;
    uint32_t lastGpLocs[8];
    VkRenderingInfo lastRi;
    VkRenderingAttachmentInfo lastColors[8];
    VkRenderingAttachmentInfo lastDepth, lastStencil;
    int lastHasDepth, lastHasStencil;
} p2bMock;

static VkResult p2b_create_rp(VkDevice d, const VkRenderPassCreateInfo *i, const VkAllocationCallbacks *a, VkRenderPass *o) {
    (void)d; (void)i; (void)a;
    p2bMock.createRpCalls++;
    *o = (VkRenderPass)(uintptr_t)(900 + p2bMock.createRpCalls);
    return VK_SUCCESS;
}
static VkResult p2b_create_rp2(VkDevice d, const VkRenderPassCreateInfo2 *i, const VkAllocationCallbacks *a, VkRenderPass *o) {
    (void)d; (void)i; (void)a;
    p2bMock.createRp2Calls++;
    *o = (VkRenderPass)(uintptr_t)(950 + p2bMock.createRp2Calls);
    return VK_SUCCESS;
}
static VkResult p2b_create_fb(VkDevice d, const VkFramebufferCreateInfo *i, const VkAllocationCallbacks *a, VkFramebuffer *o) {
    (void)d; (void)i; (void)a;
    p2bMock.createFbCalls++;
    *o = (VkFramebuffer)(uintptr_t)(960 + p2bMock.createFbCalls);
    return VK_SUCCESS;
}
static VkResult p2b_create_gp(VkDevice d, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *a, VkPipeline *o) {
    (void)d; (void)c; (void)n; (void)a;
    p2bMock.createGpCalls++;
    p2bMock.lastGpRp = info->renderPass;
    p2bMock.lastGpHasPrci = 0;
    p2bMock.lastGpHasLoc = 0;
    for (const VkBaseInStructure *s = (const VkBaseInStructure *)info->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) {
            const VkPipelineRenderingCreateInfo *pr = (const VkPipelineRenderingCreateInfo *)s;
            p2bMock.lastGpHasPrci = 1;
            p2bMock.lastGpColorCount = pr->colorAttachmentCount;
            p2bMock.lastGpDepthFmt = pr->depthAttachmentFormat;
            p2bMock.lastGpStencilFmt = pr->stencilAttachmentFormat;
        } else if (s->sType == VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_LOCATION_INFO) {
            const VkRenderingAttachmentLocationInfo *li = (const VkRenderingAttachmentLocationInfo *)s;
            p2bMock.lastGpHasLoc = 1;
            for (uint32_t k = 0; k < li->colorAttachmentCount && k < 8; k++)
                p2bMock.lastGpLocs[k] = li->pColorAttachmentLocations[k];
        }
    }
    *o = (VkPipeline)(uintptr_t)(800 + p2bMock.createGpCalls);
    return VK_SUCCESS;
}
static void p2b_begin_rp(VkCommandBuffer cb, const VkRenderPassBeginInfo *i, VkSubpassContents c) { (void)cb; (void)i; (void)c; p2bMock.beginRpCalls++; }
static void p2b_end_rp(VkCommandBuffer cb) { (void)cb; p2bMock.endRpCalls++; }
static void p2b_begin_rp2(VkCommandBuffer cb, const VkRenderPassBeginInfo *i, const VkSubpassBeginInfo *si) {
    (void)cb; (void)si;
    p2bMock.resolveDepthExtent = i->renderArea.extent;
}
static void p2b_end_rp2(VkCommandBuffer cb, const VkSubpassEndInfo *si) { (void)cb; (void)si; }
static void p2b_begin_dyn(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    (void)cb;
    p2bMock.beginDynCalls++;
    p2bMock.lastRi = *ri;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && i < 8; i++)
        p2bMock.lastColors[i] = ri->pColorAttachments[i];
    p2bMock.lastHasDepth = ri->pDepthAttachment != NULL;
    if (ri->pDepthAttachment) p2bMock.lastDepth = *ri->pDepthAttachment;
    p2bMock.lastHasStencil = ri->pStencilAttachment != NULL;
    if (ri->pStencilAttachment) p2bMock.lastStencil = *ri->pStencilAttachment;
}
static void p2b_end_dyn(VkCommandBuffer cb) { (void)cb; p2bMock.endDynCalls++; }
static void p2b_resolve_img(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t rc, const VkImageResolve *r) {
    (void)cb; (void)s; (void)sl; (void)d; (void)dl;
    assert(rc == 1 && r);
    p2bMock.resolveExtent = r->extent;
    p2bMock.resolveImgCalls++;
}
static void p2b_set_locs(VkCommandBuffer cb, const VkRenderingAttachmentLocationInfo *li) {
    (void)cb;
    p2bMock.setLocCalls++;
    p2bMock.lastLocCount = li->colorAttachmentCount;
    for (uint32_t k = 0; k < li->colorAttachmentCount && k < 8; k++)
        p2bMock.lastLocs[k] = li->pColorAttachmentLocations[k];
}
static void p2b_set_in_idx(VkCommandBuffer cb, const VkRenderingInputAttachmentIndexInfo *ii) {
    (void)cb; (void)ii;
}

static void test_phase2b_dynamic_rendering_resolve_and_local_read(void) {
    memset(&p2bMock, 0, sizeof(p2bMock));
    rn_vk svk;
    init_dedup_render_vk(&svk);
    svk.isNavi33 = 1;
    svk.dynamicRendering = 1;
    svk.dynamicRenderingLocalRead = 1;
    svk.depthStencilResolve = 1;
    svk.supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT | VK_RESOLVE_MODE_MAX_BIT;
    svk.supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT | VK_RESOLVE_MODE_MIN_BIT;
    svk.independentResolve = VK_TRUE;
    svk.CreateRenderPass = p2b_create_rp;
    svk.CreateRenderPass2 = p2b_create_rp2;
    svk.CreateFramebuffer = p2b_create_fb;
    svk.CreateGraphicsPipelines = p2b_create_gp;
    svk.CmdBeginRenderPass = p2b_begin_rp;
    svk.CmdEndRenderPass = p2b_end_rp;
    svk.CmdBeginRendering = p2b_begin_dyn;
    svk.CmdEndRendering = p2b_end_dyn;
    svk.CmdResolveImage = p2b_resolve_img;
    svk.CmdSetRenderingAttachmentLocations = p2b_set_locs;
    svk.CmdSetRenderingInputAttachmentIndices = p2b_set_in_idx;

    assert(rn_vk_supports_dynamic_rendering(&svk));
    assert(rn_vk_supports_dynamic_rendering_local_read(&svk));

    // 1. Dynamic rendering + inline MSAA color & depth/stencil resolve with STORE_OP_DONT_CARE.
    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_render_desc msDesc = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 4,
        .depth_stencil_format = RN_VK_DEPTH32_STENCIL8,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *msPipe = rn_vk_render_create(&svk, &msDesc);
    assert(msPipe && msPipe->useDynamicRendering && msPipe->rp == VK_NULL_HANDLE);
    assert(p2bMock.createRpCalls == 0 && p2bMock.lastGpRp == VK_NULL_HANDLE && p2bMock.lastGpHasPrci && !p2bMock.lastGpHasLoc);
    assert(p2bMock.lastGpColorCount == 1 && p2bMock.lastGpDepthFmt == VK_FORMAT_D32_SFLOAT_S8_UINT && p2bMock.lastGpStencilFmt == VK_FORMAT_D32_SFLOAT_S8_UINT);

    rn_vk_image msColor = {.img = (VkImage)(uintptr_t)30, .view = (VkImageView)(uintptr_t)130, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 32, .h = 32, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_4_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    rn_vk_image resColor = {.img = (VkImage)(uintptr_t)31, .view = (VkImageView)(uintptr_t)131, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 32, .h = 32, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    rn_vk_image msDepth = {.img = (VkImage)(uintptr_t)32, .view = (VkImageView)(uintptr_t)132, .format = RN_VK_DEPTH32_STENCIL8,
        .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 32, .h = 32, .d = 1, .levels = 1, .layers = 1, .texel = 8,
        .samples = VK_SAMPLE_COUNT_4_BIT, .initialized = 1, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    rn_vk_image resDepth = {.img = (VkImage)(uintptr_t)33, .view = (VkImageView)(uintptr_t)133, .format = RN_VK_DEPTH32_STENCIL8,
        .fmt = VK_FORMAT_D32_SFLOAT_S8_UINT, .aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .w = 32, .h = 32, .d = 1, .levels = 1, .layers = 1, .texel = 8,
        .samples = VK_SAMPLE_COUNT_1_BIT, .initialized = 1, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    const rn_vk_target tg = {.image = &msColor, .resolve = &resColor, .clear = 1, .discard = 1, .color = {0.25f, 0.5f, 0.75f, 1.0f}};
    const rn_vk_depth_target dt = {.image = &msDepth, .resolve = &resDepth, .clear_depth = 1, .clear_stencil = 1,
        .depth = 1.0f, .stencil = 7u, .discard = 1, .depth_resolve_mode = 1, .stencil_resolve_mode = 0};
    const rn_vk_draw dr = {.pipe = msPipe, .vertex_count = 3, .instance_count = 1};
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_ex(batch, &tg, 1, &dt, NULL, &dr, 1) == 0);
    assert(p2bMock.createRpCalls == 0 && p2bMock.createRp2Calls == 0 && p2bMock.createFbCalls == 0);
    assert(p2bMock.beginRpCalls == 0 && p2bMock.endRpCalls == 0 && p2bMock.resolveImgCalls == 0);
    assert(p2bMock.beginDynCalls == 1 && p2bMock.endDynCalls == 1);
    assert(p2bMock.lastColors[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && p2bMock.lastColors[0].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(p2bMock.lastColors[0].resolveMode == VK_RESOLVE_MODE_AVERAGE_BIT && p2bMock.lastColors[0].resolveImageView == resColor.view);
    assert(p2bMock.lastHasDepth && p2bMock.lastDepth.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && p2bMock.lastDepth.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(p2bMock.lastDepth.resolveMode == VK_RESOLVE_MODE_MIN_BIT && p2bMock.lastDepth.resolveImageView == resDepth.view);
    assert(p2bMock.lastHasStencil && p2bMock.lastStencil.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && p2bMock.lastStencil.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(p2bMock.lastStencil.resolveMode == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT && p2bMock.lastStencil.resolveImageView == resDepth.view);
    rn_vk_render_batch_abort(batch);

    // 2. Vulkan 1.4 dynamicRenderingLocalRead color attachment remapping (skips SPIR-V rewrite!).
    // Deliberately pass non-SPIR-V bytes in fs so remap_fragment_locations would fail if called.
    const uint32_t nonSpv[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    rn_vk_render_desc mapLogical = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = nonSpv, .fs_bytes = sizeof(nonSpv),
        .ntargets = 2, .target_formats = {RN_VK_RGBA8, RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .blend = {
            [0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15},
            [1] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15},
        },
    };
    // Swap logical 0 -> physical 1, logical 1 -> physical 0.
    rn_vk_color_layout swapLayout = {
        .count = 2,
        .formats = {RN_VK_RGBA8, RN_VK_RGBA8},
        .mapping = (1u << 0) | (0u << 3) | (2u << 6) | (3u << 9) | (4u << 12) | (5u << 15) | (6u << 18) | (7u << 21),
    };
    rn_vk_render *mappedPipe = rn_vk_render_create_mapped(&svk, &mapLogical, &swapLayout);
    assert(mappedPipe && mappedPipe->useDynamicRendering && mappedPipe->hasColorLocationMap);
    assert(p2bMock.lastGpHasLoc && p2bMock.lastGpLocs[0] == 1u && p2bMock.lastGpLocs[1] == 0u);
    rn_vk_render *idPipe = rn_vk_render_create(&svk, &mapLogical);
    assert(idPipe && idPipe->useDynamicRendering && !idPipe->hasColorLocationMap);

    rn_vk_image c0 = {.img = (VkImage)(uintptr_t)40, .view = (VkImageView)(uintptr_t)140, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    rn_vk_image c1 = {.img = (VkImage)(uintptr_t)41, .view = (VkImageView)(uintptr_t)141, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const rn_vk_target tgs[2] = {{.image = &c0}, {.image = &c1}};
    const rn_vk_draw draws[3] = {
        {.pipe = mappedPipe, .vertex_count = 3, .instance_count = 1},
        {.pipe = mappedPipe, .vertex_count = 3, .instance_count = 1},
        {.pipe = idPipe, .vertex_count = 3, .instance_count = 1},
    };
    batch = rn_vk_render_batch_begin(&svk);
    assert(batch && rn_vk_render_pass_ex(batch, tgs, 2, NULL, NULL, draws, 3) == 0);
    // Draw 0 sets {1, 0}, Draw 1 deduplicates, Draw 2 resets to identity {0, 1} -> 2 calls, 0 restarts.
    assert(p2bMock.setLocCalls == 2 && p2bMock.lastLocCount == 2 && p2bMock.lastLocs[0] == 0u && p2bMock.lastLocs[1] == 1u);
    assert(p2bMock.beginDynCalls == 2 && p2bMock.endDynCalls == 2 && p2bMock.createFbCalls == 0);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, mappedPipe);
    rn_vk_render_destroy(&svk, idPipe);

    // A partial resolve must preserve pixels outside the render area, whether
    // the pass only clears or also draws. A new source must not widen the
    // resolve. A new destination must have zeroes in its untouched border.
    const rn_vk_pass_extra partial = {.render_area_w = 17, .render_area_h = 11};
    svk.CmdPipelineBarrier = ra_barrier;
    svk.CmdClearColorImage = ra_clear_color;
    svk.CmdClearDepthStencilImage = ra_clear_depth;
    svk.CmdClearAttachments = ra_clear_attachments;
    for (unsigned cold = 0; cold < 4; cold++) for (unsigned draws = 0; draws <= 1; draws++) {
        const int coldSource = !!(cold & 1), coldDest = !!(cold & 2);
        msColor.initialized = msDepth.initialized = !coldSource;
        resColor.initialized = resDepth.initialized = !coldDest;
        msColor.layout = coldSource ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        msDepth.layout = coldSource ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        resColor.layout = resDepth.layout = coldDest ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        memset(&raMock, 0, sizeof(raMock));
        raMock.trackedTargetImg = resColor.img;
        p2bMock.resolveImgCalls = 0;
        batch = rn_vk_render_batch_begin(&svk);
        assert(batch && !rn_vk_render_pass_ex(batch, &tg, 1, &dt, &partial, draws ? &dr : NULL, draws));
        assert(p2bMock.resolveImgCalls == 1 && p2bMock.resolveExtent.width == 17 &&
               p2bMock.resolveExtent.height == 11 && p2bMock.resolveExtent.depth == 1);
        assert(p2bMock.lastRi.renderArea.extent.width == 17 && p2bMock.lastRi.renderArea.extent.height == 11);
        assert(p2bMock.lastDepth.resolveImageView == resDepth.view && p2bMock.lastStencil.resolveImageView == resDepth.view);
        assert(coldDest || !raMock.undefDiscardTargets);
        assert(raMock.clearColorCalls == (unsigned)(coldSource + coldDest));
        assert(raMock.clearDepthCalls == (unsigned)(coldSource + coldDest));
        rn_vk_render_batch_abort(batch);
        assert(resColor.initialized == !coldDest && resDepth.initialized == !coldDest);
        assert(resColor.layout == (coldDest ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
    }
    rn_vk_render_destroy(&svk, msPipe);

    // The separate depth/stencil render pass must honor the same bounds.
    svk.dynamicRendering = 0;
    svk.CmdBeginRenderPass2 = p2b_begin_rp2;
    svk.CmdEndRenderPass2 = p2b_end_rp2;
    batch = rn_vk_render_batch_begin(&svk);
    assert(batch && !rn_vk_render_pass_ex(batch, NULL, 0, &dt, &partial, NULL, 0));
    assert(p2bMock.resolveDepthExtent.width == 17 && p2bMock.resolveDepthExtent.height == 11);
    rn_vk_render_batch_abort(batch);

    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static struct {
    unsigned legacyBarriers, barrier2Calls, imgBarrier2Calls, memBarrier2Calls;
    VkMemoryBarrier2 lastMemB2[8];
    unsigned memB2Count;
    VkImageMemoryBarrier2 lastImgB2[8];
    unsigned imgB2Count;
    unsigned dslCalls, pushDslFlagsCalls;
    unsigned allocSetCalls, updateSetCalls, bindSetCalls, pushDescCalls;
    VkPipelineBindPoint lastPushBindPoint;
    uint32_t lastPushSet;
    uint32_t lastPushWriteCount;
} p3aMock;

static void p3a_legacy_barrier(VkCommandBuffer cb, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f,
    uint32_t mc, const VkMemoryBarrier *m, uint32_t bc, const VkBufferMemoryBarrier *b, uint32_t ic, const VkImageMemoryBarrier *im) {
    (void)cb; (void)s; (void)d; (void)f; (void)mc; (void)m; (void)bc; (void)b; (void)ic; (void)im;
    p3aMock.legacyBarriers++;
}
static void p3a_barrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    (void)cb;
    p3aMock.barrier2Calls++;
    for (uint32_t i = 0; i < di->memoryBarrierCount; i++) {
        p3aMock.memBarrier2Calls++;
        if (p3aMock.memB2Count < 8) p3aMock.lastMemB2[p3aMock.memB2Count++] = di->pMemoryBarriers[i];
    }
    for (uint32_t i = 0; i < di->imageMemoryBarrierCount; i++) {
        p3aMock.imgBarrier2Calls++;
        if (p3aMock.imgB2Count < 8) p3aMock.lastImgB2[p3aMock.imgB2Count++] = di->pImageMemoryBarriers[i];
    }
}
static VkResult p3a_create_dsl(VkDevice d, const VkDescriptorSetLayoutCreateInfo *info, const VkAllocationCallbacks *a, VkDescriptorSetLayout *o) {
    (void)d; (void)a;
    p3aMock.dslCalls++;
    if (info->flags & VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR) p3aMock.pushDslFlagsCalls++;
    *o = (VkDescriptorSetLayout)(uintptr_t)(1200 + p3aMock.dslCalls);
    return VK_SUCCESS;
}
static VkResult p3a_alloc_ds(VkDevice d, const VkDescriptorSetAllocateInfo *info, VkDescriptorSet *o) {
    (void)d;
    p3aMock.allocSetCalls += info->descriptorSetCount;
    for (uint32_t i = 0; i < info->descriptorSetCount; i++) o[i] = (VkDescriptorSet)(uintptr_t)(1400 + p3aMock.allocSetCalls + i);
    return VK_SUCCESS;
}
static void p3a_update_ds(VkDevice d, uint32_t nw, const VkWriteDescriptorSet *w, uint32_t nc, const VkCopyDescriptorSet *c) {
    (void)d; (void)w; (void)nc; (void)c;
    p3aMock.updateSetCalls += nw;
}
static void p3a_bind_ds(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl, uint32_t first, uint32_t cnt,
    const VkDescriptorSet *sets, uint32_t dc, const uint32_t *doffs) {
    (void)cb; (void)bp; (void)pl; (void)first; (void)cnt; (void)sets; (void)dc; (void)doffs;
    p3aMock.bindSetCalls++;
}
static void p3a_push_desc(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl, uint32_t set, uint32_t wc, const VkWriteDescriptorSet *w) {
    (void)cb; (void)pl; (void)w;
    p3aMock.pushDescCalls++;
    p3aMock.lastPushBindPoint = bp;
    p3aMock.lastPushSet = set;
    p3aMock.lastPushWriteCount = wc;
}

static void test_phase3a_sync2_barriers_and_gfx_push_descriptors(void) {
    memset(&p3aMock, 0, sizeof(p3aMock));
    rn_vk svk;
    init_dedup_render_vk(&svk);
    svk.isNavi33 = 1;
    svk.sync2 = 1;
    svk.pushDescriptor = 1;
    svk.maxPushDescriptors = 32;
    svk.maxDynUniform = 4;
    svk.maxDynStorage = 4;
    svk.uniformAlign = 256;
    svk.storageAlign = 16;
    svk.CmdPipelineBarrier = p3a_legacy_barrier;
    svk.CmdPipelineBarrier2 = p3a_barrier2;
    svk.CreateDescriptorSetLayout = p3a_create_dsl;
    svk.AllocateDescriptorSets = p3a_alloc_ds;
    svk.UpdateDescriptorSets = p3a_update_ds;
    svk.CmdBindDescriptorSets = p3a_bind_ds;
    svk.CmdPushDescriptorSetKHR = p3a_push_desc;

    const uint32_t dummySpv[5] = {0x07230203u, 0x00010000u, 0, 1, 0};
    rn_vk_image c0 = {.img = (VkImage)(uintptr_t)50, .view = (VkImageView)(uintptr_t)150, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    rn_vk_image texA = {.img = (VkImage)(uintptr_t)51, .view = (VkImageView)(uintptr_t)151, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    rn_vk_image texB = {.img = (VkImage)(uintptr_t)52, .view = (VkImageView)(uintptr_t)152, .format = RN_VK_RGBA8,
        .fmt = VK_FORMAT_R8G8B8A8_UNORM, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .w = 16, .h = 16, .d = 1, .levels = 1, .layers = 1, .texel = 4, .samples = VK_SAMPLE_COUNT_1_BIT,
        .color = 1, .initialized = 1, .layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};

    // 1. Fragment-only bindings -> pure push descriptors (zero pool alloc, zero UpdateDescriptorSets, zero BindDescriptorSets).
    // Also verify sync2 narrowed Compute -> Gfx memory barrier and exact per-image layout transition barriers.
    rn_vk_binding fbinds[1] = {{.binding = 0, .kind = RN_VK_SAMPLED_IMAGE, .count = 1}};
    rn_vk_render_desc d1 = {
        .vs = dummySpv, .vs_bytes = sizeof(dummySpv), .fs = dummySpv, .fs_bytes = sizeof(dummySpv),
        .fbinds = fbinds, .nfbind = 1,
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .topology = 3, .samples = 1,
        .blend = {[0] = {.enabled = 0, .src_rgb = 1, .src_a = 1, .write_mask = 15}},
    };
    rn_vk_render *rp1 = rn_vk_render_create(&svk, &d1);
    assert(rp1 && rp1->pushDescStage == 1 && p3aMock.pushDslFlagsCalls == 1);

    rn_vk_arg fa0 = {.image = &texA}, fa1 = {.image = &texA}, fa2 = {.image = &texB};
    const rn_vk_target tg = {.image = &c0, .clear = 1};
    const rn_vk_draw draws1[3] = {
        {.pipe = rp1, .fargs = &fa0, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp1, .fargs = &fa1, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp1, .fargs = &fa2, .vertex_count = 3, .instance_count = 1},
    };
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(&svk);
    assert(batch);
    batch->dirtyCompute = 1;
    assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws1, 3) == 0);
    assert(p3aMock.legacyBarriers == 0 && p3aMock.barrier2Calls >= 2);
    assert(p3aMock.memB2Count >= 1);
    assert(p3aMock.lastMemB2[0].srcStageMask == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    assert(p3aMock.lastMemB2[0].dstStageMask == VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
    // Image barriers: texA transitioned COLOR_ATTACHMENT_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL,
    // c0 transitioned UNDEFINED (cleared) -> COLOR_ATTACHMENT_OPTIMAL with srcStageMask == NONE.
    int sawTexA = 0, sawC0 = 0;
    for (unsigned i = 0; i < p3aMock.imgB2Count; i++) {
        if (p3aMock.lastImgB2[i].image == texA.img) {
            assert(p3aMock.lastImgB2[i].srcStageMask == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
            assert(p3aMock.lastImgB2[i].dstAccessMask == VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            sawTexA = 1;
        }
        if (p3aMock.lastImgB2[i].image == c0.img) {
            assert(p3aMock.lastImgB2[i].srcStageMask == VK_PIPELINE_STAGE_2_NONE);
            assert(p3aMock.lastImgB2[i].dstStageMask == VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);
            sawC0 = 1;
        }
    }
    assert(sawTexA && sawC0);
    // Pure push descriptor pass: 0 allocations, 0 updates, 0 binds, 2 pushes (draw 1 deduplicated!).
    assert(p3aMock.allocSetCalls == 0 && p3aMock.updateSetCalls == 0 && p3aMock.bindSetCalls == 0);
    assert(p3aMock.pushDescCalls == 2 && p3aMock.lastPushBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS &&
        p3aMock.lastPushSet == 1 && p3aMock.lastPushWriteCount == 1);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, rp1);

    // 2. Hybrid pipeline: VS Set 0 (dynamic UBO pooled) + FS Set 1 (push descriptors) + Transfer -> Gfx sync2 barrier.
    memset(&p3aMock, 0, sizeof(p3aMock));
    rn_vk_binding vbinds[1] = {{.binding = 0, .kind = RN_VK_UNIFORM_BUFFER, .count = 1}};
    rn_vk_render_desc d2 = d1;
    d2.vbinds = vbinds;
    d2.nvbind = 1;
    rn_vk_render *rp2 = rn_vk_render_create(&svk, &d2);
    assert(rp2 && rp2->pushDescStage == 1 && rp2->dynCount[0] == 1 && rp2->dynCount[1] == 0);

    rn_vk_buffer ubuf = {.buf = (VkBuffer)(uintptr_t)60, .size = 1024};
    rn_vk_arg va0 = {.buffer = &ubuf, .offset = 0, .range = 256};
    rn_vk_arg va1 = {.buffer = &ubuf, .offset = 256, .range = 256};
    const rn_vk_draw draws2[3] = {
        {.pipe = rp2, .vargs = &va0, .fargs = &fa0, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp2, .vargs = &va1, .fargs = &fa1, .vertex_count = 3, .instance_count = 1},
        {.pipe = rp2, .vargs = &va1, .fargs = &fa2, .vertex_count = 3, .instance_count = 1},
    };
    batch = rn_vk_render_batch_begin(&svk);
    assert(batch);
    batch->dirtyTransfer = 1;
    assert(rn_vk_render_pass_ex(batch, &tg, 1, NULL, NULL, draws2, 3) == 0);
    assert(p3aMock.legacyBarriers == 0 && p3aMock.memB2Count >= 1);
    assert(p3aMock.lastMemB2[0].srcStageMask == VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
    assert(p3aMock.lastMemB2[0].dstStageMask == VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
    // VS Set 0 allocates & updates 1 shared dynamic UBO set; binds on Draw 0 and Draw 1 (skipped on Draw 2).
    // FS Set 1 pushes on Draw 0 and Draw 2 (skipped on Draw 1).
    assert(p3aMock.allocSetCalls == 1 && p3aMock.updateSetCalls == 1);
    assert(p3aMock.bindSetCalls == 2 && p3aMock.pushDescCalls == 2);
    rn_vk_render_batch_abort(batch);
    rn_vk_render_destroy(&svk, rp2);

    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

// Milestone 1 tests: vkQueueSubmit2 + timelineSemaphore, batched RT AS + vkCmdCopyQueryPoolResults,
// and O(1) hashed batched sparse binds.
static struct {
    unsigned submit2Calls;
    uint64_t lastSignalVal;
    uint64_t counterVal;
    unsigned getCounterCalls;
    unsigned waitSemCalls;
    uint64_t lastWaitVal;
    unsigned buildAsCalls;
    unsigned copyQueryCalls;
    unsigned createPoolCalls;
    unsigned destroyPoolCalls;
    unsigned queueBindSparseCalls;
    unsigned totalImgBinds;
    unsigned totalOpaqueBinds;
} m1Mock;

static VkResult m1_queue_submit2(VkQueue q, uint32_t count, const VkSubmitInfo2 *infos, VkFence f) {
    (void)q; (void)f;
    m1Mock.submit2Calls += count;
    if (count && infos && infos[0].signalSemaphoreInfoCount && infos[0].pSignalSemaphoreInfos)
        m1Mock.lastSignalVal = infos[0].pSignalSemaphoreInfos[0].value;
    return VK_SUCCESS;
}
static VkResult m1_get_sem_val(VkDevice dev, VkSemaphore sem, uint64_t *val) {
    (void)dev; (void)sem;
    m1Mock.getCounterCalls++;
    *val = m1Mock.counterVal;
    return VK_SUCCESS;
}
static VkResult m1_wait_sems(VkDevice dev, const VkSemaphoreWaitInfo *info, uint64_t timeout) {
    (void)dev; (void)timeout;
    m1Mock.waitSemCalls++;
    if (info && info->semaphoreCount && info->pValues) {
        m1Mock.lastWaitVal = info->pValues[0];
        if (m1Mock.counterVal < m1Mock.lastWaitVal) m1Mock.counterVal = m1Mock.lastWaitVal;
    }
    return VK_SUCCESS;
}
static VkResult m1_create_cmd_pool(VkDevice dev, const VkCommandPoolCreateInfo *info, const VkAllocationCallbacks *a, VkCommandPool *p) {
    (void)dev; (void)info; (void)a;
    m1Mock.createPoolCalls++;
    *p = (VkCommandPool)(uintptr_t)(0x800 + m1Mock.createPoolCalls);
    return VK_SUCCESS;
}
static void m1_destroy_cmd_pool(VkDevice dev, VkCommandPool p, const VkAllocationCallbacks *a) {
    (void)dev; (void)p; (void)a;
    m1Mock.destroyPoolCalls++;
}
static VkResult m1_create_query_pool(VkDevice dev, const VkQueryPoolCreateInfo *info, const VkAllocationCallbacks *a, VkQueryPool *qp) {
    (void)dev; (void)info; (void)a;
    *qp = (VkQueryPool)(uintptr_t)0x901;
    return VK_SUCCESS;
}
static void m1_destroy_query_pool(VkDevice dev, VkQueryPool qp, const VkAllocationCallbacks *a) { (void)dev; (void)qp; (void)a; }
static void m1_cmd_reset_qp(VkCommandBuffer cb, VkQueryPool qp, uint32_t first, uint32_t count) { (void)cb; (void)qp; (void)first; (void)count; }
static void m1_cmd_write_as_props(VkCommandBuffer cb, uint32_t n, const VkAccelerationStructureKHR *as, VkQueryType qt, VkQueryPool qp, uint32_t q) {
    (void)cb; (void)n; (void)as; (void)qt; (void)qp; (void)q;
}
static void m1_cmd_copy_qp_results(VkCommandBuffer cb, VkQueryPool qp, uint32_t first, uint32_t count,
                                   VkBuffer dst, VkDeviceSize off, VkDeviceSize stride, VkQueryResultFlags flags) {
    (void)cb; (void)qp; (void)first; (void)count; (void)dst; (void)off; (void)stride; (void)flags;
    m1Mock.copyQueryCalls++;
}
static void m1_cmd_build_as(VkCommandBuffer cb, uint32_t count, const VkAccelerationStructureBuildGeometryInfoKHR *infos,
                            const VkAccelerationStructureBuildRangeInfoKHR *const *ranges) {
    (void)cb; (void)infos; (void)ranges;
    m1Mock.buildAsCalls += count;
}
static void m1_cmd_barrier2(VkCommandBuffer cb, const VkDependencyInfo *dep) { (void)cb; (void)dep; }
static VkResult m1_queue_bind_sparse(VkQueue q, uint32_t count, const VkBindSparseInfo *infos, VkFence f) {
    (void)q; (void)f;
    m1Mock.queueBindSparseCalls++;
    for (uint32_t i = 0; i < count; i++) {
        for (uint32_t j = 0; j < infos[i].imageBindCount; j++)
            m1Mock.totalImgBinds += infos[i].pImageBinds[j].bindCount;
        for (uint32_t j = 0; j < infos[i].imageOpaqueBindCount; j++)
            m1Mock.totalOpaqueBinds += infos[i].pImageOpaqueBinds[j].bindCount;
    }
    return VK_SUCCESS;
}

static void test_m1_timeline_rt_batch_and_sparse_hash(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    memset(&m1Mock, 0, sizeof(m1Mock));
    svk.queueSubmit2 = 1;
    svk.timelineSemaphore = 1;
    svk.submitTimeline = (VkSemaphore)(uintptr_t)0x777;
    svk.QueueSubmit2 = m1_queue_submit2;
    svk.GetSemaphoreCounterValue = m1_get_sem_val;
    svk.WaitSemaphores = m1_wait_sems;
    svk.CreateCommandPool = m1_create_cmd_pool;
    svk.DestroyCommandPool = m1_destroy_cmd_pool;
    svk.CreateQueryPool = m1_create_query_pool;
    svk.DestroyQueryPool = m1_destroy_query_pool;
    svk.CmdResetQueryPool = m1_cmd_reset_qp;
    svk.CmdCopyQueryPoolResults = m1_cmd_copy_qp_results;
    svk.CmdWriteAccelerationStructuresPropertiesKHR = m1_cmd_write_as_props;
    svk.CmdBuildAccelerationStructuresKHR = m1_cmd_build_as;
    svk.CmdPipelineBarrier2 = m1_cmd_barrier2;
    svk.sync2 = 1;
    svk.accelerationStructure = 1;
    svk.QueueBindSparse = m1_queue_bind_sparse;
    svk.sparseBinding = 1;
    svk.sparseResidency = 1;

    // 1. vkQueueSubmit2 + timelineSemaphore monotonic serials & fast wait paths.
    assert(rn_vk_supports_timeline_semaphore(&svk) && rn_vk_supports_queue_submit2(&svk));
    uint64_t ser = 0;
    lock_submit(&svk);
    assert(submit_command(&svk, "m1", (VkCommandBuffer)(uintptr_t)1, (VkFence)(uintptr_t)1, &ser) == VK_SUCCESS && ser == 1);
    assert(submit_command(&svk, "m1", (VkCommandBuffer)(uintptr_t)1, (VkFence)(uintptr_t)1, &ser) == VK_SUCCESS && ser == 2);
    unlock_submit(&svk);
    assert(m1Mock.submit2Calls == 2 && m1Mock.lastSignalVal == 2 && rn_vk_submitted_serial(&svk) == 2);
    // Hardware already reached 2: GetSemaphoreCounterValue fast-path avoids WaitSemaphores.
    m1Mock.counterVal = 2;
    assert(rn_vk_wait_timeline_serial(&svk, 2, 1000000) == 0);
    assert(m1Mock.getCounterCalls == 1 && m1Mock.waitSemCalls == 0 && rn_vk_completed_serial(&svk) == 2);
    // Already completed <= completedSerial: zero Vulkan calls at all!
    assert(rn_vk_wait_timeline_serial(&svk, 1, 1000000) == 0 && m1Mock.getCounterCalls == 1);
    // Submit #3 (pending): WaitSemaphores is called once for value 3.
    lock_submit(&svk);
    assert(submit_command(&svk, "m1", (VkCommandBuffer)(uintptr_t)1, (VkFence)(uintptr_t)1, &ser) == VK_SUCCESS && ser == 3);
    unlock_submit(&svk);
    assert(rn_vk_wait_timeline_serial(&svk, 3, 1000000) == 0 && m1Mock.waitSemCalls == 1 && m1Mock.lastWaitVal == 3);

    // 2. Batched RT AS: 2 writes + GPU-direct vkCmdCopyQueryPoolResults share ONE transient pool and ONE submit!
    rn_vk_accel_struct as0 = {.handle = (VkAccelerationStructureKHR)(uintptr_t)0x1001, .deviceAddress = 0x10000, .size = 4096};
    rn_vk_accel_struct as1 = {.handle = (VkAccelerationStructureKHR)(uintptr_t)0x1002, .deviceAddress = 0x20000, .size = 4096};
    rn_vk_buffer dstBuf = {.buf = (VkBuffer)(uintptr_t)0x2001, .size = 64};
    unsigned prevSubmits = m1Mock.submit2Calls;
    rn_vk_accel_batch *ab = rn_vk_accel_batch_begin(&svk);
    assert(ab && m1Mock.createPoolCalls == 1);
    assert(rn_vk_accel_batch_write_compacted_size(ab, &as0, &dstBuf, 0, 0) == 0);
    assert(rn_vk_accel_batch_write_compacted_size(ab, &as1, &dstBuf, 8, 1) == 0);
    assert(m1Mock.submit2Calls == prevSubmits); // nothing submitted yet!
    assert(rn_vk_accel_batch_finish(ab, 1) == 0);
    assert(m1Mock.submit2Calls == prevSubmits + 1 && m1Mock.copyQueryCalls == 2 && m1Mock.destroyPoolCalls == 1);

    // 3. O(1) hashed sparse tile table + rn_vk_sparse_bind_batch combines 64 tile binds + mip tail into ONE QueueBindSparse!
    rn_vk_heap *sheap = rn_vk_sparse_heap_create(&svk, 16u * 1024u * 1024u, 65536u);
    assert(sheap);
    rn_sparse_tile_table *stbl = calloc(1, sizeof(*stbl));
    assert(stbl && !pthread_mutex_init(&stbl->lock, NULL));
    rn_vk_image sim = {.img = (VkImage)(uintptr_t)0x3001, .isSparse = 1, .heap = sheap, .sparseTable = stbl,
                       .w = 1024, .h = 1024, .d = 1, .levels = 4, .layers = 1,
                       .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .sparseAspect = VK_IMAGE_ASPECT_COLOR_BIT,
                       .sparseTileW = 64, .sparseTileH = 64, .sparseTileD = 1,
                       .sparseFirstMipInTail = 3, .sparseTailSize = 65536, .sparseSingleMipTail = 1};
    rn_vk_sparse_region regs[65];
    for (unsigned i = 0; i < 64; i++) {
        regs[i] = (rn_vk_sparse_region){.mip = 0, .slice = 0, .tx = i % 16, .ty = i / 16, .tz = 0,
                                        .tw_cnt = 1, .th_cnt = 1, .td_cnt = 1};
    }
    regs[64] = (rn_vk_sparse_region){.mip = 3, .slice = 0, .tx = 0, .ty = 0, .tz = 0,
                                     .tw_cnt = 1, .th_cnt = 1, .td_cnt = 1};
    assert(rn_vk_sparse_bind_batch(&svk, &sim, regs, 65, 1) == 0);
    assert(m1Mock.queueBindSparseCalls == 1 && m1Mock.totalImgBinds == 64 && m1Mock.totalOpaqueBinds == 1);
    assert(stbl->count == 65 && stbl->hashCap >= 128);
    // Unmap a subset and verify O(1) hash lookup removes them cleanly.
    assert(rn_vk_sparse_bind_batch(&svk, &sim, regs, 16, 0) == 0);
    assert(m1Mock.queueBindSparseCalls == 2 && stbl->count == 49);
    // Re-bind all 65 -> 16 newly mapped + 49 already mapped = 65 total, zero duplicates.
    assert(rn_vk_sparse_bind_batch(&svk, &sim, regs, 65, 1) == 0);
    assert(stbl->count == 65);
    rn_sparse_image_cleanup(&sim);
    assert(!sim.sparseTable);
    rn_vk_heap_destroy(&svk, sheap);

    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static struct {
    unsigned fmtProps2Calls;
    unsigned transitionCalls;
    unsigned copyMemToImgCalls;
    unsigned copyImgToMemCalls;
    uint8_t imgPixels[4096];
    VkImageLayout lastTransitionNew;
    unsigned gplPreCreateCalls;
    unsigned gplFragCreateCalls;
    unsigned gplLinkCreateCalls;
    unsigned monoCreateCalls;
    unsigned getDescCalls;
    VkDescriptorImageInfo sampled;
    VkImageView attachment;
    unsigned bindDescBufCalls;
    unsigned setDescOffCalls;
    unsigned allocDescSetCalls;
    unsigned updateDescSetCalls;
    VkRenderingFragmentShadingRateAttachmentInfoKHR lastVrsAtt;
    int sawVrsAtt;
    VkExtent2D lastFsrSize;
    VkFragmentShadingRateCombinerOpKHR lastFsrComb[2];
    unsigned setFsrCalls;
    VkDeviceSize lastBoundBufs[2];
    VkDeviceSize lastSetOffs[2];
    uint32_t lastSetCount;
} m2Mock;

static void m2_fmt_props2(VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties2 *p2) {
    (void)pd; (void)fmt;
    m2Mock.fmtProps2Calls++;
    p2->formatProperties.optimalTilingFeatures =
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)p2->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
            ((VkFormatProperties3 *)s)->optimalTilingFeatures =
                VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
                VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT;
        }
    }
}
static VkResult m2_transition_layout(VkDevice dev, uint32_t cnt, const VkHostImageLayoutTransitionInfo *tr) {
    (void)dev;
    m2Mock.transitionCalls += cnt;
    if (cnt) m2Mock.lastTransitionNew = tr[cnt - 1].newLayout;
    return VK_SUCCESS;
}
static VkResult m2_copy_mem_to_img(VkDevice dev, const VkCopyMemoryToImageInfo *ci) {
    (void)dev;
    m2Mock.copyMemToImgCalls++;
    const VkMemoryToImageCopy *r = &ci->pRegions[0];
    // This fixture uploads an RGBA8 texture and an R8_UINT shading-rate map.
    const size_t texel = ci->dstImageLayout == VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR ? 1u : 4u;
    const size_t n = (size_t)r->imageExtent.width * r->imageExtent.height * texel;
    if (n <= sizeof(m2Mock.imgPixels) && r->pHostPointer)
        memcpy(m2Mock.imgPixels, r->pHostPointer, n);
    return VK_SUCCESS;
}
static VkResult m2_copy_img_to_mem(VkDevice dev, const VkCopyImageToMemoryInfo *ci) {
    (void)dev;
    m2Mock.copyImgToMemCalls++;
    const VkImageToMemoryCopy *r = &ci->pRegions[0];
    const size_t n = (size_t)r->imageExtent.width * r->imageExtent.height * 4u;
    if (n <= sizeof(m2Mock.imgPixels) && r->pHostPointer)
        memcpy(r->pHostPointer, m2Mock.imgPixels, n);
    return VK_SUCCESS;
}
static VkResult m2_create_gfx_pipes(VkDevice dev, VkPipelineCache pc, uint32_t cnt,
                                    const VkGraphicsPipelineCreateInfo *ci, const VkAllocationCallbacks *a, VkPipeline *out) {
    (void)dev; (void)pc; (void)a;
    static uintptr_t nextPipe = 0x9000;
    for (uint32_t i = 0; i < cnt; i++) {
        int isPre = 0, isFrag = 0, isViOrFo = 0, isLink = 0;
        for (const VkBaseInStructure *s = (const VkBaseInStructure *)ci[i].pNext; s; s = s->pNext) {
            if (s->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT) {
                const VkGraphicsPipelineLibraryCreateInfoEXT *gi = (const VkGraphicsPipelineLibraryCreateInfoEXT *)s;
                if (gi->flags & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) isPre = 1;
                if (gi->flags & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) isFrag = 1;
                if (gi->flags & (VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT |
                                 VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)) isViOrFo = 1;
            } else if (s->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) {
                isLink = 1;
            }
        }
        if (isPre) m2Mock.gplPreCreateCalls++;
        else if (isFrag) m2Mock.gplFragCreateCalls++;
        else if (isLink) m2Mock.gplLinkCreateCalls++;
        else if (!isViOrFo) m2Mock.monoCreateCalls++;
        out[i] = (VkPipeline)(uintptr_t)(++nextPipe);
    }
    return VK_SUCCESS;
}
static void m2_get_dsl_size(VkDevice dev, VkDescriptorSetLayout dsl, VkDeviceSize *sz) {
    (void)dev; (void)dsl;
    *sz = 128u;
}
static void m2_get_dsl_bind_off(VkDevice dev, VkDescriptorSetLayout dsl, uint32_t binding, VkDeviceSize *off) {
    (void)dev; (void)dsl;
    *off = (VkDeviceSize)binding * 32u;
}
static void m2_get_desc(VkDevice dev, const VkDescriptorGetInfoEXT *info, size_t sz, void *dst) {
    (void)dev;
    m2Mock.getDescCalls++;
    if (info->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) m2Mock.sampled = *info->data.pSampledImage;
    memset(dst, (int)(0xA0 + (info->type & 0x1F)), sz);
    if (info->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER && info->data.pStorageBuffer && sz >= 8)
        memcpy(dst, &info->data.pStorageBuffer->address, 8);
}
static void m2_cmd_bind_desc_bufs(VkCommandBuffer cb, uint32_t cnt, const VkDescriptorBufferBindingInfoEXT *infos) {
    (void)cb;
    m2Mock.bindDescBufCalls++;
    for (uint32_t i = 0; i < cnt && i < 2; i++) m2Mock.lastBoundBufs[i] = infos[i].address;
}
static void m2_cmd_set_desc_offs(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout pl,
                                 uint32_t firstSet, uint32_t setCnt, const uint32_t *bufIdxs, const VkDeviceSize *offs) {
    (void)cb; (void)bp; (void)pl; (void)bufIdxs;
    m2Mock.setDescOffCalls++;
    m2Mock.lastSetCount = setCnt;
    for (uint32_t i = 0; i < setCnt && firstSet + i < 2; i++) m2Mock.lastSetOffs[firstSet + i] = offs[i];
}
static VkResult m2_alloc_desc_sets(VkDevice dev, const VkDescriptorSetAllocateInfo *ai, VkDescriptorSet *sets) {
    (void)dev; (void)ai; (void)sets;
    m2Mock.allocDescSetCalls++;
    return VK_SUCCESS;
}
static void m2_update_desc_sets(VkDevice dev, uint32_t wc, const VkWriteDescriptorSet *w, uint32_t cc, const VkCopyDescriptorSet *c) {
    (void)dev; (void)w; (void)cc; (void)c;
    m2Mock.updateDescSetCalls += wc;
}
static void m2_cmd_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    (void)cb;
    assert(!raMock.rendering);
    raMock.rendering = 1;
    if (ri->colorAttachmentCount) m2Mock.attachment = ri->pColorAttachments[0].imageView;
    for (const VkBaseInStructure *s = (const VkBaseInStructure *)ri->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR) {
            m2Mock.lastVrsAtt = *(const VkRenderingFragmentShadingRateAttachmentInfoKHR *)s;
            m2Mock.sawVrsAtt = 1;
        }
    }
}
static void m2_cmd_set_fsr(VkCommandBuffer cb, const VkExtent2D *sz, const VkFragmentShadingRateCombinerOpKHR comb[2]) {
    (void)cb;
    m2Mock.setFsrCalls++;
    m2Mock.lastFsrSize = *sz;
    m2Mock.lastFsrComb[0] = comb[0];
    m2Mock.lastFsrComb[1] = comb[1];
}
static VkDeviceAddress m2_get_bda(VkDevice dev, const VkBufferDeviceAddressInfo *info) {
    (void)dev;
    return 0x10000000ull + (uint64_t)(uintptr_t)info->buffer * 4096ull;
}
static VkResult m2_map_mem(VkDevice dev, VkDeviceMemory mem, VkDeviceSize off, VkDeviceSize sz, VkMemoryMapFlags fl, void **pp) {
    (void)dev; (void)mem; (void)off; (void)fl;
    const size_t n = (sz == 0 || sz == VK_WHOLE_SIZE || sz > (8u << 20))
        ? (size_t)((RN_VK_FRAME_SLOTS + 1u) * RN_VK_DESCBUF_SLOT_BYTES) : (size_t)sz;
    *pp = calloc(1, n);
    return *pp ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}
static void m2_free_mem_noop(VkDevice dev, VkDeviceMemory mem, const VkAllocationCallbacks *a) {
    (void)dev; (void)mem; (void)a;
}
static void m2_noop_bind_pipe(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) { (void)cb; (void)bp; (void)p; }
static void m2_noop_viewport(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkViewport *v) { (void)cb; (void)f; (void)c; (void)v; }
static void m2_noop_scissor(VkCommandBuffer cb, uint32_t f, uint32_t c, const VkRect2D *s) { (void)cb; (void)f; (void)c; (void)s; }
static void m2_noop_blend(VkCommandBuffer cb, const float c[4]) { (void)cb; (void)c; }
static void m2_noop_stencil(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t r) { (void)cb; (void)f; (void)r; }
static void m2_noop_bias(VkCommandBuffer cb, float a, float b, float c) { (void)cb; (void)a; (void)b; (void)c; }
static void m2_noop_draw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) { (void)cb; (void)vc; (void)ic; (void)fv; (void)fi; }
static VkResult m2_create_sm(VkDevice d, const VkShaderModuleCreateInfo *i, const VkAllocationCallbacks *a, VkShaderModule *o) { (void)d; (void)i; (void)a; static uintptr_t n = 1; *o = (VkShaderModule)(++n); return VK_SUCCESS; }
static void m2_destroy_sm(VkDevice d, VkShaderModule m, const VkAllocationCallbacks *a) { (void)d; (void)m; (void)a; }
static VkResult m2_create_dsl(VkDevice d, const VkDescriptorSetLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkDescriptorSetLayout *o) { (void)d; (void)i; (void)a; static uintptr_t n = 1; *o = (VkDescriptorSetLayout)(++n); return VK_SUCCESS; }
static void m2_destroy_dsl(VkDevice d, VkDescriptorSetLayout m, const VkAllocationCallbacks *a) { (void)d; (void)m; (void)a; }
static VkResult m2_create_pl(VkDevice d, const VkPipelineLayoutCreateInfo *i, const VkAllocationCallbacks *a, VkPipelineLayout *o) { (void)d; (void)i; (void)a; static uintptr_t n = 1; *o = (VkPipelineLayout)(++n); return VK_SUCCESS; }
static void m2_destroy_pl(VkDevice d, VkPipelineLayout m, const VkAllocationCallbacks *a) { (void)d; (void)m; (void)a; }
static void m2_destroy_pipe(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) { (void)d; (void)p; (void)a; }
static VkResult m2_create_sampler(VkDevice d, const VkSamplerCreateInfo *i, const VkAllocationCallbacks *a, VkSampler *o) { (void)d; (void)i; (void)a; static uintptr_t n = 1; *o = (VkSampler)(++n); return VK_SUCCESS; }
static void m2_destroy_sampler(VkDevice d, VkSampler s, const VkAllocationCallbacks *a) { (void)d; (void)s; (void)a; }
static VkResult m2_create_img(VkDevice d, const VkImageCreateInfo *i, const VkAllocationCallbacks *a, VkImage *o) { (void)d; (void)i; (void)a; static uintptr_t n = 1; *o = (VkImage)(++n); return VK_SUCCESS; }
static void m2_destroy_img(VkDevice d, VkImage im, const VkAllocationCallbacks *a) { (void)d; (void)im; (void)a; }
static void m2_destroy_img_view(VkDevice d, VkImageView iv, const VkAllocationCallbacks *a) { (void)d; (void)iv; (void)a; }
static void m2_cmd_copy_img_to_buf(VkCommandBuffer cb, VkImage im, VkImageLayout l, VkBuffer b, uint32_t rc, const VkBufferImageCopy *r) { (void)cb; (void)im; (void)l; (void)b; (void)rc; (void)r; }
static void m2_get_img_mr(VkDevice d, VkImage img, VkMemoryRequirements *mr) { (void)d; (void)img; mr->size = 4096; mr->alignment = 256; mr->memoryTypeBits = 3u; }
static void m2_get_buf_mr(VkDevice d, VkBuffer buf, VkMemoryRequirements *mr) { (void)d; (void)buf; mr->size = (RN_VK_FRAME_SLOTS + 1u) * RN_VK_DESCBUF_SLOT_BYTES; mr->alignment = 256; mr->memoryTypeBits = 2u; }
static VkResult m2_img_fmt_props(VkPhysicalDevice pd, VkFormat f, VkImageType t, VkImageTiling ti, VkImageUsageFlags u, VkImageCreateFlags fl, VkImageFormatProperties *out) {
    (void)pd; (void)f; (void)t; (void)ti; (void)u; (void)fl;
    *out = (VkImageFormatProperties){.maxExtent = {8192, 8192, 256}, .maxMipLevels = 14, .maxArrayLayers = 256, .sampleCounts = VK_SAMPLE_COUNT_1_BIT};
    return VK_SUCCESS;
}
static void m2_fmt_props(VkPhysicalDevice pd, VkFormat f, VkFormatProperties *fp) {
    (void)pd; (void)f;
    fp->optimalTilingFeatures = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR;
}

static void test_m2_host_copy_vrs_gpl_and_descbuf(void) {
    rn_vk svk;
    init_slab_mock_vk(&svk);
    memset(&m2Mock, 0, sizeof(m2Mock));
    svk.slabInit = 0;
    svk.apiVersion = VK_API_VERSION_1_4;
    svk.isNavi33 = 1;
    svk.sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    svk.storageAlign = 16;
    svk.uniformAlign = 16;
    svk.dynamicRendering = 1;
    svk.hostImageCopy = 1;
    svk.gpl = 1;
    svk.gplFastLinking = 1;
    svk.bufferDeviceAddress = 1;
    svk.descriptorBuffer = 1;
    svk.descBufOffsetAlign = 16;
    svk.descBufSizes.sampler = 16;
    svk.descBufSizes.sampledImage = 32;
    svk.descBufSizes.storageImage = 32;
    svk.descBufSizes.uniformBuffer = 16;
    svk.descBufSizes.storageBuffer = 16;
    svk.descBufSizes.uniformTexelBuffer = 16;
    svk.descBufSizes.storageTexelBuffer = 16;
    svk.descBufSizes.accelStruct = 16;
    svk.attachmentShadingRate = 1;
    svk.pipelineShadingRate = 1;
    svk.shadingRate = 1;
    svk.vrsTexelWidth = 8;
    svk.vrsTexelHeight = 8;
    svk.mp.memoryTypeCount = 2;
    svk.mp.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    svk.mp.memoryTypes[1].propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    svk.GetPhysicalDeviceFormatProperties = m2_fmt_props;
    svk.GetPhysicalDeviceFormatProperties2 = m2_fmt_props2;
    svk.GetPhysicalDeviceImageFormatProperties = m2_img_fmt_props;
    svk.GetImageMemoryRequirements = m2_get_img_mr;
    svk.GetBufferMemoryRequirements = m2_get_buf_mr;
    svk.GetBufferDeviceAddress = m2_get_bda;
    svk.MapMemory = m2_map_mem;
    svk.FreeMemory = m2_free_mem_noop;
    svk.CopyMemoryToImage = m2_copy_mem_to_img;
    svk.CopyImageToMemory = m2_copy_img_to_mem;
    svk.TransitionImageLayout = m2_transition_layout;
    svk.CreateShaderModule = m2_create_sm;
    svk.DestroyShaderModule = m2_destroy_sm;
    svk.CreateDescriptorSetLayout = m2_create_dsl;
    svk.DestroyDescriptorSetLayout = m2_destroy_dsl;
    svk.CreatePipelineLayout = m2_create_pl;
    svk.DestroyPipelineLayout = m2_destroy_pl;
    svk.CreateGraphicsPipelines = m2_create_gfx_pipes;
    svk.DestroyPipeline = m2_destroy_pipe;
    svk.CreateSampler = m2_create_sampler;
    svk.DestroySampler = m2_destroy_sampler;
    svk.CreateImage = m2_create_img;
    svk.DestroyImage = m2_destroy_img;
    svk.DestroyImageView = m2_destroy_img_view;
    svk.CmdCopyImageToBuffer = m2_cmd_copy_img_to_buf;
    svk.GetDescriptorSetLayoutSizeEXT = m2_get_dsl_size;
    svk.GetDescriptorSetLayoutBindingOffsetEXT = m2_get_dsl_bind_off;
    svk.GetDescriptorEXT = m2_get_desc;
    svk.CmdBindDescriptorBuffersEXT = m2_cmd_bind_desc_bufs;
    svk.CmdSetDescriptorBufferOffsetsEXT = m2_cmd_set_desc_offs;
    svk.AllocateDescriptorSets = m2_alloc_desc_sets;
    svk.UpdateDescriptorSets = m2_update_desc_sets;
    svk.CmdBeginRendering = m2_cmd_begin_rendering;
    svk.CmdEndRendering = ra_end_rp;
    svk.CmdCopyImage = ra_copy_image;
    svk.CmdSetFragmentShadingRateKHR = m2_cmd_set_fsr;
    svk.CmdBindPipeline = m2_noop_bind_pipe;
    svk.CmdSetViewport = m2_noop_viewport;
    svk.CmdSetScissor = m2_noop_scissor;
    svk.CmdSetBlendConstants = m2_noop_blend;
    svk.CmdSetStencilReference = m2_noop_stencil;
    svk.CmdSetDepthBias = m2_noop_bias;
    svk.CmdDraw = m2_noop_draw;

    assert(rn_vk_supports_host_image_copy(&svk) && rn_vk_supports_attachment_shading_rate(&svk));
    assert(rn_vk_supports_gpl(&svk) && rn_vk_supports_descriptor_buffer(&svk));

    // 1. VK_EXT_host_image_copy: sampled-only color texture skips staging buffer & copies directly via CPU.
    rn_vk_image *tex = rn_vk_image_create_layout_usage(&svk, RN_VK_RGBA8, 8, 8, 1, 1, 1, 1, RN_IMAGE_2D, NULL, RN_VK_IMG_USAGE_SHADER_READ);
    assert(tex && rn_vk_image_is_host_transfer(tex) && tex->stage == NULL);
    uint8_t srcPx[256], dstPx[256];
    for (unsigned i = 0; i < sizeof(srcPx); i++) srcPx[i] = (uint8_t)(i ^ 0x5Au);
    assert(rn_vk_image_host_copy_to_image(&svk, tex, 0, 0, 0, 0, 0, 8, 8, 1, srcPx, 32, 0) == 1);
    assert(m2Mock.transitionCalls == 1 && m2Mock.lastTransitionNew == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(m2Mock.copyMemToImgCalls == 1 && tex->initialized == 1 && tex->dirty == 0);
    memset(dstPx, 0, sizeof(dstPx));
    assert(rn_vk_image_host_copy_from_image(&svk, tex, 0, 0, 0, 0, 0, 8, 8, 1, dstPx, 32, 0) == 1);
    assert(m2Mock.copyImgToMemCalls == 1 && memcmp(srcPx, dstPx, sizeof(srcPx)) == 0);
    // Render target texture must NOT use hostTransfer (retains VRAM + DCC).
    rn_vk_image *rt = rn_vk_image_create_layout_usage(&svk, RN_VK_RGBA8, 8, 8, 1, 1, 1, 1, RN_IMAGE_2D, NULL,
        RN_VK_IMG_USAGE_RENDER_TARGET | RN_VK_IMG_USAGE_SHADER_READ);
    assert(rt && !rn_vk_image_is_host_transfer(rt));

    // 2. VK_EXT_graphics_pipeline_library (GPL): 2nd PSO sharing VS+FS hits BOTH shader libraries & fast-links!
    static const uint32_t fakeVs[6] = {0x07230203u, 0x00010000u, 0, 1, 0, 0x1111u};
    static const uint32_t fakeFs[6] = {0x07230203u, 0x00010000u, 0, 1, 0, 0x2222u};
    static const rn_vk_binding vbinds[1] = {{.binding = 0, .kind = RN_VK_BUFFER, .count = 1}};
    static const rn_vk_binding fbinds[2] = {
        {.binding = 0, .kind = RN_VK_SAMPLED_IMAGE, .count = 1},
        {.binding = 1, .kind = RN_VK_SAMPLER, .count = 1},
    };
    rn_vk_render_desc rd = {
        .vs = fakeVs, .vs_bytes = sizeof(fakeVs), .fs = fakeFs, .fs_bytes = sizeof(fakeFs),
        .nvbind = 1, .vbinds = vbinds, .nfbind = 2, .fbinds = fbinds,
        .ntargets = 1, .target_formats = {RN_VK_RGBA8}, .samples = 1, .topology = 3,
    };
    rn_vk_render *p1 = rn_vk_render_create(&svk, &rd);
    assert(p1 && p1->useDescBuf == 1);
    assert(m2Mock.gplPreCreateCalls == 1 && m2Mock.gplFragCreateCalls == 1 && m2Mock.gplLinkCreateCalls == 1 && m2Mock.monoCreateCalls == 0);
    // Second pipeline with different blend state reuses BOTH cached GPL libraries (0 extra shader builds!).
    rd.blend[0].enabled = 1;
    rn_vk_render *p2 = rn_vk_render_create(&svk, &rd);
    assert(p2 && p2->useDescBuf == 1);
    assert(m2Mock.gplPreCreateCalls == 1 && m2Mock.gplFragCreateCalls == 1 && m2Mock.gplLinkCreateCalls == 2);

    // 3. VK_EXT_descriptor_buffer: 2 draws with identical args emit 1 BindDescriptorBuffersEXT, 1 SetOffsets, 0 Allocate/UpdateDescriptorSets!
    rn_vk_buffer vbuf = {.buf = (VkBuffer)(uintptr_t)0x401, .size = 256, .address = 0x55550000ull};
    rn_vk_sampler smp = {.s = (VkSampler)(uintptr_t)0x501};
    rn_vk_arg vargs[1] = {{.buffer = &vbuf, .offset = 0, .range = 256}};
    rn_vk_arg fargs[2] = {{.image = tex}, {.sampler = &smp}};
    rn_vk_target tgt = {.image = rt, .clear = 1};
    rn_vk_draw draws[2] = {
        {.pipe = p1, .vargs = vargs, .fargs = fargs, .vertex_count = 3, .instance_count = 1},
        {.pipe = p1, .vargs = vargs, .fargs = fargs, .vertex_count = 3, .instance_count = 1},
    };
    rn_vk_render_batch *b = rn_vk_render_batch_begin(&svk);
    assert(b);
    assert(rn_vk_render_pass_ex(b, &tgt, 1, NULL, NULL, draws, 2) == 0);
    assert(rn_vk_render_batch_finish(b) == 0);
    assert(m2Mock.allocDescSetCalls == 0 && m2Mock.updateDescSetCalls == 0);
    assert(m2Mock.bindDescBufCalls == 1 && m2Mock.setDescOffCalls == 1 && m2Mock.lastSetCount == 2);
    assert(smp.descReady == 1);
    assert(m2Mock.sampled.imageView == tex->view && !svk.clrScratch[0]);

    // The dynamic-rendering/descriptor-buffer path keeps the real attachment
    // through the restart and encodes the private view with its sampled layout.
    fargs[0].image = rt;
    tgt.clear = 0;
    raMock.copyImgCalls = 0;
    b = rn_vk_render_batch_begin(&svk);
    assert(b && rn_vk_render_pass_ex(b, &tgt, 1, NULL, NULL, draws, 2) == 0);
    rn_vk_image *snapshot = svk.clrScratch[0];
    assert(snapshot && m2Mock.attachment == rt->view && m2Mock.sampled.imageView == snapshot->view);
    assert(m2Mock.sampled.imageView != rt->view && m2Mock.sampled.imageLayout == sampled_layout_for(snapshot));
    assert(!raMock.rendering && raMock.copyImgCalls == 2 && raMock.lastCopySrc == rt->img && raMock.lastCopyDst == snapshot->img);
    assert(!m2Mock.allocDescSetCalls && !m2Mock.updateDescSetCalls && fargs[0].image == rt);
    assert(rn_vk_render_batch_finish(b) == 0);
    fargs[0].image = tex;
    tgt.clear = 1;

    // 4. Per-tile VRS attachment: rn_vk_vrs_image_create + VkRenderingFragmentShadingRateAttachmentInfoKHR + {KEEP, REPLACE}.
    uint8_t vrsRates[4] = {0x00, 0x05, 0x05, 0x0A};
    rn_vk_image *vrsImg = rn_vk_vrs_image_create(&svk, 2, 2, 1, vrsRates);
    assert(vrsImg && vrsImg->hostTransfer == 1 && vrsImg->layout == VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR);
    assert(!memcmp(m2Mock.imgPixels, vrsRates, sizeof(vrsRates)));
    rd.has_shading_rate = 1;
    rn_vk_render *pVrs = rn_vk_render_create(&svk, &rd);
    assert(pVrs && pVrs->hasAttachmentShadingRate == 1);
    rn_vk_draw vrsDraw = {.pipe = pVrs, .vargs = vargs, .fargs = fargs, .vertex_count = 3, .instance_count = 1};
    rn_vk_pass_extra vrsExtra = {.shading_rate_size = {2, 2}, .shading_rate_image = vrsImg};
    b = rn_vk_render_batch_begin(&svk);
    assert(b);
    assert(rn_vk_render_pass_ex(b, &tgt, 1, NULL, &vrsExtra, &vrsDraw, 1) == 0);
    assert(rn_vk_render_batch_finish(b) == 0);
    assert(m2Mock.sawVrsAtt == 1 && m2Mock.lastVrsAtt.imageView == vrsImg->view);
    assert(m2Mock.lastVrsAtt.imageLayout == VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR);
    assert(m2Mock.lastVrsAtt.shadingRateAttachmentTexelSize.width == 8 && m2Mock.lastVrsAtt.shadingRateAttachmentTexelSize.height == 8);
    assert(m2Mock.setFsrCalls == 1 && m2Mock.lastFsrComb[0] == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR &&
           m2Mock.lastFsrComb[1] == VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR);

    rn_vk_render_destroy(&svk, p1);
    rn_vk_render_destroy(&svk, p2);
    rn_vk_render_destroy(&svk, pVrs);
    rn_vk_image_destroy(&svk, vrsImg);
    image_destroy_now(&svk, snapshot);
    svk.clrScratch[0] = NULL;
    rn_vk_image_destroy(&svk, tex);
    rn_vk_image_destroy(&svk, rt);
    image_cache_purge(&svk);
    rn_vk_gpl_cleanup(&svk);
    if (svk.descBufRing) free(svk.descBufRing->map);
    rn_vk_descbuf_cleanup(&svk);
    free(svk.passLayouts); free(svk.passAllocSets); free(svk.passSets);
    free(svk.passSlotAllocIdx); free(svk.passStageReused); free(svk.passPushOff);
    free(svk.passDbAddr); free(svk.passDbOff); free(svk.passDescCache);
    free(svk.passIn); free(svk.passOut); free(svk.passWrites);
    free(svk.passBufInfo); free(svk.passImgInfo); free(svk.passTexelViews);
    pthread_mutex_destroy(&svk.slabLock);
    pthread_mutex_destroy(&svk.retireLock);
    pthread_mutex_destroy(&svk.renderPoolLock);
    pthread_mutex_destroy(&svk.submitLock);
    pthread_mutex_destroy(&svk.recordLock);
}

static unsigned auditFillBarriers;
static void audit_fill_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                               VkDependencyFlags dep, uint32_t mbc, const VkMemoryBarrier *mb,
                               uint32_t bbc, const VkBufferMemoryBarrier *bb, uint32_t ibc, const VkImageMemoryBarrier *ib) {
    (void)cb; (void)dep; (void)mbc; (void)mb; (void)ibc; (void)ib;
    if ((src & VK_PIPELINE_STAGE_TRANSFER_BIT) && (dst & VK_PIPELINE_STAGE_TRANSFER_BIT) && bbc == 1 && bb &&
        (bb[0].srcAccessMask & VK_ACCESS_TRANSFER_WRITE_BIT) && (bb[0].dstAccessMask & VK_ACCESS_TRANSFER_WRITE_BIT))
        auditFillBarriers++;
}

static void test_audit_vk_regressions(void) {
    // 1. Sub-word fill_buffer emits TRANSFER_WRITE->TRANSFER_WRITE barrier between CmdFillBuffer and CmdCopyBuffer,
    //    and releases upload scratch cleanly if init_buffer fails.
    rn_vk vk = {.CmdPipelineBarrier = audit_fill_barrier, .CmdFillBuffer = model_fill, .CmdCopyBuffer = model_fill_edges};
    rn_vk_render_batch batch = {.vk = &vk, .cb = (VkCommandBuffer)(uintptr_t)1};
    uint8_t data[32], temp[256];
    rn_vk_buffer dst = {.buf = (VkBuffer)(uintptr_t)&dst, .map = data, .size = 16, .capacity = 32};
    rn_vk_buffer upload = {.buf = (VkBuffer)(uintptr_t)&upload, .map = temp, .capacity = sizeof(temp)};
    pthread_mutex_init(&vk.renderPoolLock, NULL);
    auditFillBarriers = 0;
    vk.uploadCache[0] = &upload;
    rn_vk_buffer *scratch = NULL;
    memset(data, 0x11, sizeof(data));
    assert(rn_vk_render_batch_fill_buffer(&batch, &dst, 1, 10, 0x77, &scratch) == 1);
    assert(scratch == &upload);
    assert(auditFillBarriers == 1);
    for (size_t i = 0; i < 16; i++) assert(data[i] == ((i >= 1 && i < 11) ? 0x77 : 0x11));

    // Simulate init_buffer failure (inits array overflow): scratch must be returned to uploadCache.
    rn_vk_buffer badDst = {.buf = (VkBuffer)(uintptr_t)&badDst, .size = 16, .capacity = 16, .deviceLocal = 1, .needsZero = 1};
    batch.inits.grown = batch.inits.local;
    batch.inits.count = UINT32_MAX;
    batch.inits.capacity = UINT32_MAX;
    vk.uploadCache[0] = &upload;
    scratch = (rn_vk_buffer *)(uintptr_t)0xdeadbeef;
    assert(rn_vk_render_batch_fill_buffer(&batch, &badDst, 1, 10, 0x33, &scratch) == -1);
    assert(scratch == NULL);
    assert(vk.uploadCache[0] == &upload);
    batch.inits.grown = NULL;
    batch.inits.count = 0;
    batch.inits.capacity = 0;

    // 2. O(1) power-of-two bucketed bufCache covers all 9 classes [256..65536] LIFO and purges cleanly.
    rn_vk_buffer bufs[RN_BUF_CACHE_BUCKETS];
    uint8_t dummyMap[16] = {0};
    memset(bufs, 0, sizeof(bufs));
    for (unsigned bi = 0; bi < RN_BUF_CACHE_BUCKETS; bi++) {
        const size_t cap = (size_t)256u << bi;
        bufs[bi].buf = (VkBuffer)(uintptr_t)(bi + 1);
        bufs[bi].mem = (VkDeviceMemory)(uintptr_t)(bi + 1);
        bufs[bi].map = dummyMap;
        bufs[bi].size = cap;
        bufs[bi].capacity = cap;
        assert(buffer_try_cache(&vk, &bufs[bi]) == 1);
    }
    assert(vk.bufCacheCount == RN_BUF_CACHE_BUCKETS);
    assert(vk.bufCacheBytes == ((size_t)256u << RN_BUF_CACHE_BUCKETS) - 256u);
    for (unsigned bi = 0; bi < RN_BUF_CACHE_BUCKETS; bi++) {
        assert(vk.bufCacheHeads[bi] == &bufs[bi]);
        vk.bufCacheHeads[bi] = bufs[bi].cacheNext;
        bufs[bi].cacheNext = NULL;
        vk.bufCacheCount--;
        vk.bufCacheBytes -= bufs[bi].capacity;
    }
    assert(vk.bufCacheCount == 0 && vk.bufCacheBytes == 0);

    // 3. pass_desc_cache_insert hash seed matches lookup when useDescBuf == 1.
    rn_pass_desc_entry *cache = NULL;
    uint32_t gen = 0;
    int inited = 0;
    assert(pass_desc_cache_ensure(&vk, &cache, &gen, &inited) == 1 && cache && gen == 1 && inited == 1);
    rn_vk_render pipe = {.useDescBuf = 1, .set0Stages = VK_SHADER_STAGE_VERTEX_BIT};
    pipe.n[0] = 1;
    pipe.kinds[0][0] = RN_VK_BUFFER;
    pipe.counts[0][0] = 1;
    rn_vk_buffer argBuf = {.buf = (VkBuffer)(uintptr_t)0x1234, .size = 64, .address = 0x10000};
    rn_vk_arg arg = {.buffer = &argBuf, .offset = 0};
    pass_desc_cache_insert(&vk, cache, gen, &pipe, &arg, -100, 0, 0);
    uint64_t seed = rn_hash_mix64(14695981039346656037ull, (uint64_t)0 | ((uint64_t)pipe.useDescBuf << 4));
    seed = rn_hash_mix64(seed, (uint64_t)pipe.set0Stages);
    const uint64_t expectedHash = hash_stage_args(&vk, 1, pipe.kinds[0], pipe.counts[0], pipe.isDyn[0], &arg, seed);
    const unsigned slot = (unsigned)(expectedHash & (RN_VK_PASS_DESC_CACHE_SIZE - 1u));
    assert(cache[slot].gen == gen && cache[slot].hash == expectedHash && cache[slot].allocIdx == -100);
    free(vk.passDescCache);
    vk.passDescCache = NULL;
    pthread_mutex_destroy(&vk.renderPoolLock);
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
    assert(!pthread_mutex_init(&vk.recordLock, NULL));
    assert(!pthread_mutex_init(&vk.submitLock, NULL));
    assert(!pthread_mutex_init(&vk.renderPoolLock, NULL));
    assert(!pthread_mutex_init(&vk.retireLock, NULL));
    vk.retireInit = 1;
    setenv("RN_VK_IGNORE_PERF_MARKERS", "1", 1);
    unsetenv("RN_VK_DISABLE_IMAGE_CACHE");
    unsetenv("RN_VK_DISABLE_BIG_BUF_CACHE");
    unsetenv("RN_VK_DISABLE_IMG_MEM_POOL");
    unsetenv("RN_VK_DISABLE_RENDER_AREA");
    unsetenv("RN_VK_DISABLE_CLEAR_SCRATCH");
    unsetenv("RN_VK_DISABLE_DESCRIPTOR_CACHE");
    test_video_queue_selection();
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
    test_identity_heap_slot_survives_cache_park(&vk);
    test_identity_heap_null_slot_on_release(&vk);
    test_identity_heap_dummy_slot_on_release(&vk);
    test_identity_view_keeps_heap_slot_until_gpu_done(&vk);
    test_slab_suballoc();
    test_big_buf_cache_and_img_mem_pool();
    if (!rn_profile_start()) test_render_area_and_clear_sample_scratch();
    test_small_buffer_and_upload_cache();
    test_allocation_failure_paths();
    test_import_mapping_failure_paths();
    test_host_import_budget_and_transient_retry();
    test_dynamic_idle_reclaim();
    test_host_owner_unmap_after_free();
    test_stage_pool_sub_mb_and_lazy_zero();
    test_sampler_cache();
    test_batched_host_copy();
    test_render_fixes();
    test_ms_patch_and_shared_vram();
    test_deferred_destroy_while_in_flight(&vk);
    test_frame_ring(&vk);
    test_device_loss_reclaim();
    test_fence_recycle();
    test_heap_agreement();
    test_cache_budget();
    test_bounce_transfer();
    test_sparse_surface_upload();
    test_sim_host_bounce_and_pitched_export();
    test_stage_needs_zero_concurrency();
    test_host_writeback();
    test_fragment_color_location_remap();
    if (!rn_profile_start()) test_addressable_host_import();
    test_profile_deadline();
    test_pooled_buffer_ranges();
    test_depth_copy_layout();
    test_image_copy_regions();
    test_image_copy_while_recording_does_not_deadlock(&vk);
    test_mipmap_blit_support();
    test_depth_resolve_modes();
    test_compute_limits();
    test_tier1_vk_features();
    test_dynamic_render_state_and_pipecache();
#ifdef __APPLE__
    test_async_reclaim_drain();
#endif
    test_depth_swizzle_and_sampled_views();
    test_color_swizzle_render_target();
    test_render_batch_upload_arena();
    test_addressable_buffers();
    test_render_pass_state_dedup();
    test_reusable_command_buffer();
    test_render_pass_descriptor_and_bind_dedup();
    test_multi_attachment_fb_cache_and_unzeroed_fast_path();
    test_async_record_sync_concurrency();
    test_buffer_copy_regions();
    test_buffer_fill_limits();
    if (!rn_profile_start()) test_private_buffer_initialization();
    if (!rn_profile_start()) test_copy_overwrite();
    test_merged_bugfix_regressions();
    test_phase1_bindless_dedup_and_clean_heap_barrier();
    test_identity_desktop_draw();
    test_phase2a_eds3_and_patch_cp_dynamic_state();
    test_phase2b_dynamic_rendering_resolve_and_local_read();
    test_phase3a_sync2_barriers_and_gfx_push_descriptors();
    test_m1_timeline_rt_batch_and_sparse_hash();
    test_m2_host_copy_vrs_gpl_and_descbuf();
    if (!rn_profile_start()) test_indexed_draw_bindings();
    test_audit_vk_regressions();
    pthread_mutex_destroy(&vk.retireLock);
    pthread_mutex_destroy(&vk.renderPoolLock);
    pthread_mutex_destroy(&vk.submitLock);
    pthread_mutex_destroy(&vk.recordLock);
    puts("mock frame ring, fence ordering, quarantine, recovery and IOSurface damage: PASS");
    return 0;
}
