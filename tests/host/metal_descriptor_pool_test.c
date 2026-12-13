// Exercise the actual cache lifecycle without a GPU or Vulkan loader.
#include "../../RedNaviMTL/rn_vk.c"
#include <assert.h>

static unsigned creates, resets, destroys;
static unsigned img_destroys, buf_destroys, fb_destroys, mem_frees;
static VkResult create_pool(VkDevice device, const VkDescriptorPoolCreateInfo *info, const VkAllocationCallbacks *allocator, VkDescriptorPool *pool) {
    (void)device; (void)allocator;
    assert(info->maxSets);
    *pool = (VkDescriptorPool)(uintptr_t)++creates;
    return VK_SUCCESS;
}
static VkResult reset_pool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags) {
    (void)device; (void)flags; assert(pool); resets++; return VK_SUCCESS;
}
static void destroy_pool(VkDevice device, VkDescriptorPool pool, const VkAllocationCallbacks *allocator) {
    (void)device; (void)allocator; assert(pool); destroys++;
}
static void mock_destroy_image(VkDevice d, VkImage im, const VkAllocationCallbacks *a) {
    (void)d; (void)a; assert(im); img_destroys++;
}
static void mock_destroy_buffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks *a) {
    (void)d; (void)a; assert(b); buf_destroys++;
}
static void mock_destroy_framebuffer(VkDevice d, VkFramebuffer fb, const VkAllocationCallbacks *a) {
    (void)d; (void)a; assert(fb); fb_destroys++;
}
static void mock_free_memory(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    (void)d; (void)a; assert(m); mem_frees++;
}

static void test_heap_deferred_retirement_and_framebuffer_drain(void) {
    rn_vk vk = {0};
    assert(!pthread_mutex_init(&vk.retireLock, NULL));
    vk.retireInit = 1;
    vk.dev = (VkDevice)(uintptr_t)0x1;
    vk.DestroyImage = mock_destroy_image;
    vk.DestroyBuffer = mock_destroy_buffer;
    vk.DestroyFramebuffer = mock_destroy_framebuffer;
    vk.FreeMemory = mock_free_memory;
    img_destroys = buf_destroys = fb_destroys = mem_frees = 0;

    // 1. Create a heap with 1 image and 1 buffer backed by it.
    rn_vk_heap *heap = calloc(1, sizeof(*heap));
    assert(heap);
    assert(!pthread_mutex_init(&heap->lock, NULL));
    atomic_init(&heap->refs, 1u);
    heap->memory = (VkDeviceMemory)(uintptr_t)0x1001;
    heap->size = 65536;
    heap->used = 8192;

    rn_vk_image *im = calloc(1, sizeof(*im));
    assert(im);
    im->img = (VkImage)(uintptr_t)0x2001;
    im->heap = heap;
    im->region.offset = 0;
    im->region.span = 4096;
    heap_retain(heap);

    rn_vk_buffer *buf = calloc(1, sizeof(*buf));
    assert(buf);
    buf->buf = (VkBuffer)(uintptr_t)0x3001;
    buf->heap = heap;
    buf->region.offset = 4096;
    buf->region.span = 4096;
    heap_retain(heap);

    // Link regions into heap->first so heap_give() exercises full linked-list removal.
    im->region.next = &buf->region;
    heap->first = &im->region;
    assert(atomic_load(&heap->refs) == 3u);

    // 2. Simulate GPU work in flight, destroy both children (deferred), then destroy the heap
    //    synchronously while both children are still queued in retiredHead.
    //    Heap memory must NOT be freed yet (fixes mediaanalysisd image_destroy_now UAF).
    vk.retireSubmitted = 10u;
    vk.retireCompleted = 5u;
    rn_vk_image_destroy(&vk, im);
    rn_vk_buffer_destroy(&vk, buf);
    rn_vk_heap_destroy(&vk, heap);
    assert(img_destroys == 0 && buf_destroys == 0 && mem_frees == 0);
    assert(atomic_load(&heap->refs) == 2u);

    // 3. Also enqueue a framebuffer-only retired node at serial 10 to verify drain_retired
    //    destroys it instead of leaking VkFramebuffer.
    rn_vk_retired *fbNode = calloc(1, sizeof(*fbNode));
    assert(fbNode);
    fbNode->afterSerial = 10u;
    fbNode->framebuffer = (VkFramebuffer)(uintptr_t)0x4001;
    pthread_mutex_lock(&vk.retireLock);
    fbNode->next = vk.retiredHead;
    __atomic_store_n(&vk.retiredHead, fbNode, __ATOMIC_RELEASE);
    if (!vk.retiredTail) vk.retiredTail = fbNode;
    pthread_mutex_unlock(&vk.retireLock);

    // 4. Complete serial 10 and drain: children destroy, return regions to heap, drop last
    //    heap ref (which frees VkDeviceMemory), and framebuffer is destroyed.
    vk.retireCompleted = 10u;
    drain_retired(&vk);
    assert(img_destroys == 1 && buf_destroys == 1 && fb_destroys == 1 && mem_frees == 1);
    assert(vk.retiredHead == NULL);

    // 5. Standalone heap destroyed while GPU work is in-flight defers VkFreeMemory until drain.
    rn_vk_heap *heap2 = calloc(1, sizeof(*heap2));
    assert(heap2);
    assert(!pthread_mutex_init(&heap2->lock, NULL));
    atomic_init(&heap2->refs, 1u);
    heap2->memory = (VkDeviceMemory)(uintptr_t)0x1002;
    heap2->size = 4096;
    vk.retireSubmitted = 11u;
    rn_vk_heap_destroy(&vk, heap2);
    assert(mem_frees == 1);
    assert(vk.retiredHead != NULL);
    vk.retireCompleted = 11u;
    drain_retired(&vk);
    assert(mem_frees == 2);
    assert(vk.retiredHead == NULL);

    pthread_mutex_destroy(&vk.retireLock);
    puts("heap deferred retirement and framebuffer drain: PASS");
}
int main(void) {
    rn_vk vk = {0};
    assert(!pthread_mutex_init(&vk.renderPoolLock, NULL));
    vk.CreateDescriptorPool = create_pool;
    vk.ResetDescriptorPool = reset_pool;
    vk.DestroyDescriptorPool = destroy_pool;
    uint32_t counts[8] = {3, 2, 0, 1, 0, 0, 0, 2};
    rn_descriptor_pool a = {0}, b = {0};
    if (getenv("RN_VK_DISABLE_DESCRIPTOR_CACHE")) {
        assert(render_pool_acquire(&vk, 0, 6, counts, &a));
        render_pool_release(&vk, 0, &a, 1);
        assert(!vk.renderPoolCache[0][0].handle && creates == 1 && destroys == 1 && !resets);
        pthread_mutex_destroy(&vk.renderPoolLock);
        puts("descriptor pool cache opt-out: PASS");
        return 0;
    }
    assert(render_pool_acquire(&vk, 0, 6, counts, &a));
    VkDescriptorPool first = a.handle;
    render_pool_release(&vk, 0, &a, 1);
    assert(creates == 1 && resets == 1 && !destroys);
    assert(render_pool_acquire(&vk, 0, 6, counts, &a) && a.handle == first);

    // Overlapping checkouts across RN_VK_FRAME_SLOTS (3) concurrent frames must not share or destroy pools.
    rn_descriptor_pool c = {0};
    assert(render_pool_acquire(&vk, 0, 6, counts, &b) && b.handle != a.handle);
    assert(render_pool_acquire(&vk, 0, 6, counts, &c) && c.handle != a.handle && c.handle != b.handle);
    render_pool_release(&vk, 0, &a, 1);
    render_pool_release(&vk, 0, &b, 1);
    render_pool_release(&vk, 0, &c, 1);
    assert(creates == 3 && destroys == 0);

    // Re-acquiring 3 overlapping pools reuses all 3 with zero new creations or destructions.
    assert(render_pool_acquire(&vk, 0, 6, counts, &a));
    assert(render_pool_acquire(&vk, 0, 6, counts, &b));
    assert(render_pool_acquire(&vk, 0, 6, counts, &c));
    assert(a.handle != b.handle && b.handle != c.handle && a.handle != c.handle);
    render_pool_release(&vk, 0, &a, 1);
    render_pool_release(&vk, 0, &b, 1);
    render_pool_release(&vk, 0, &c, 1);
    assert(creates == 3 && destroys == 0);

    // Overflow past RN_VK_RENDER_POOL_DEPTH destroys only the excess pool.
    rn_descriptor_pool extra[RN_VK_RENDER_POOL_DEPTH + 1] = {{0}};
    for (unsigned i = 0; i < RN_VK_RENDER_POOL_DEPTH + 1; i++)
        assert(render_pool_acquire(&vk, 0, 6, counts, &extra[i]));
    assert(creates == RN_VK_RENDER_POOL_DEPTH + 1);
    for (unsigned i = 0; i < RN_VK_RENDER_POOL_DEPTH + 1; i++)
        render_pool_release(&vk, 0, &extra[i], 1);
    assert(destroys == 1);

    counts[0] = 100;
    counts[3] = 0;
    assert(render_pool_acquire(&vk, 0, 60, counts, &a));
    assert(a.counts[0] >= 100 && a.sets >= 60 && creates == RN_VK_RENDER_POOL_DEPTH + 2 && destroys == 2);
    assert(a.counts[3] >= 1); // Growth must retain capacity needed by alternating pass layouts.
    unsigned previousResets = resets;
    render_pool_release(&vk, 0, &a, 0);
    assert(resets == previousResets && destroys == 3);

    // Verify completed == 0 on an empty slot never inserts into the cache.
    assert(render_pool_acquire(&vk, 1, 6, counts, &a));
    previousResets = resets;
    render_pool_release(&vk, 1, &a, 0);
    assert(!vk.renderPoolCache[1][0].handle && resets == previousResets && destroys == 4);
    pthread_mutex_destroy(&vk.renderPoolLock);
    test_heap_deferred_retirement_and_framebuffer_drain();
    puts("descriptor pool reuse, multi-slot async caching, growth, exclusive checkout, and failed-pass exclusion: PASS");
    return 0;
}
