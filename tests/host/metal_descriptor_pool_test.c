// Exercise the actual cache lifecycle without a GPU or Vulkan loader.
#include "../../RedNaviMTL/rn_vk.c"
#include <assert.h>

static unsigned creates, resets, destroys;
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
        assert(!vk.renderPoolCache[0].handle && creates == 1 && destroys == 1 && !resets);
        pthread_mutex_destroy(&vk.renderPoolLock);
        puts("descriptor pool cache opt-out: PASS");
        return 0;
    }
    assert(render_pool_acquire(&vk, 0, 6, counts, &a));
    VkDescriptorPool first = a.handle;
    render_pool_release(&vk, 0, &a, 1);
    assert(creates == 1 && resets == 1 && !destroys);
    assert(render_pool_acquire(&vk, 0, 6, counts, &a) && a.handle == first);
    // An overlapping checkout must not share the borrowed pool.
    assert(render_pool_acquire(&vk, 0, 6, counts, &b) && b.handle != a.handle);
    render_pool_release(&vk, 0, &a, 1);
    render_pool_release(&vk, 0, &b, 1);
    assert(creates == 2 && destroys == 1);
    counts[0] = 100;
    counts[3] = 0;
    assert(render_pool_acquire(&vk, 0, 60, counts, &a));
    assert(a.counts[0] >= 100 && a.sets >= 60 && creates == 3 && destroys == 2);
    assert(a.counts[3] >= 1); // Growth must retain capacity needed by alternating pass layouts.
    unsigned previousResets = resets;
    render_pool_release(&vk, 0, &a, 0);
    assert(!vk.renderPoolCache[0].handle && resets == previousResets && destroys == 3);
    pthread_mutex_destroy(&vk.renderPoolLock);
    puts("descriptor pool reuse, growth, exclusive checkout, and failed-pass exclusion: PASS");
    return 0;
}
