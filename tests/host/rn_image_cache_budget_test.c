// ADA-015 verification: the surface image cache budget is a pure function of
// the device-local heap the driver reports (plus explicit env overrides), not
// of the executable's identity.  Sweeps heap sizes across the floor, the
// proportional band and the ceiling, and the stage halving.
#include "../../RedNaviMTL/rn_vk.c"
#include <assert.h>
#include <stdio.h>

static VkPhysicalDeviceMemoryProperties props(uint64_t deviceLocalBytes, uint32_t heaps) {
    VkPhysicalDeviceMemoryProperties mp;
    memset(&mp, 0, sizeof(mp));
    mp.memoryHeapCount = heaps;
    uint64_t per = deviceLocalBytes / heaps;
    for (uint32_t i = 0; i < heaps; i++) {
        mp.memoryHeaps[i].size = per;
        mp.memoryHeaps[i].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
    }
    return mp;
}

int main(void) {
    configure_vk_env();     // no overrides in the environment of the test runner
    assert(!vk_image_cache_bytes_override && !vk_image_cache_stage_override);

    const size_t floorBytes = RN_VK_IMAGE_CACHE_BYTES;
    const size_t stageFloor = RN_VK_IMAGE_CACHE_STAGE_BYTES;
    const size_t ceiling = RN_VK_CACHE_CEILING_BYTES;

    // Below the floor: a tiny heap still gets the long-standing default, so
    // hand-built instances and small cards keep a usable cache.
    VkPhysicalDeviceMemoryProperties small = props(512ull << 20, 1);
    assert(rn_vk_cache_budget(&small, 0, 0) == floorBytes);
    assert(rn_vk_cache_budget(&small, 0, 1) == stageFloor);

    // The proportional band: exactly deviceLocal / 24, stage exactly half of
    // the image budget before its own clamping.  An 8 GB card (the RX 7600)
    // lands in this band: 8 GiB / 24 = 341.33 MiB, stage half of that.
    VkPhysicalDeviceMemoryProperties rx7600 = props(8ull << 30, 1);
    size_t budget = rn_vk_cache_budget(&rx7600, 0, 0);
    assert(budget == (size_t)((8ull << 30) / RN_VK_CACHE_HEAP_FRACTION));
    assert(budget > floorBytes && budget < ceiling);
    assert(rn_vk_cache_budget(&rx7600, 0, 1) == budget / 2);

    // Multiple device-local heaps sum; non-local heaps do not count.
    VkPhysicalDeviceMemoryProperties multi = props(8ull << 30, 2);
    multi.memoryHeapCount = 3;
    multi.memoryHeaps[2].size = 64ull << 30;            // huge but host-visible only
    multi.memoryHeaps[2].flags = 0;                     // not DEVICE_LOCAL
    assert(rn_vk_cache_budget(&multi, 0, 0) == budget);

    // The ceiling: very large cards pin no more than the desktop ever needed.
    VkPhysicalDeviceMemoryProperties huge = props(64ull << 30, 1);
    assert(rn_vk_cache_budget(&huge, 0, 0) == ceiling);
    assert(rn_vk_cache_budget(&huge, 0, 1) == ceiling / 2);

    // Determinism: the same inputs give the same budget repeatedly, and the
    // result depends on nothing but the memory properties and the override.
    // There is no process-identity input to sweep: the function's only inputs
    // are its arguments, and repeated calls across the sweep are stable.
    for (int i = 0; i < 100; i++) {
        assert(rn_vk_cache_budget(&small, 0, 0) == floorBytes);
        assert(rn_vk_cache_budget(&rx7600, 0, 0) == budget);
        assert(rn_vk_cache_budget(&huge, 0, 0) == ceiling);
    }

    // Monotonic non-decreasing across the whole sweep, with exactly one
    // proportional region between floor and ceiling plateaus.
    size_t prev = 0;
    int proportional = 0;
    for (uint64_t gb = 1; gb <= 64; gb++) {
        VkPhysicalDeviceMemoryProperties mp = props(gb << 30, 1);
        size_t b = rn_vk_cache_budget(&mp, 0, 0);
        assert(b >= prev);
        if (b > floorBytes && b < ceiling) proportional++;
        prev = b;
    }
    assert(proportional > 0);

    // Explicit overrides win over hardware derivation, for both budgets.
    size_t explicitBytes = 200u << 20;
    assert(rn_vk_cache_budget(&rx7600, explicitBytes, 0) == explicitBytes);
    assert(rn_vk_cache_budget(&rx7600, explicitBytes, 1) == explicitBytes);

    // The admission bound of a hand-built instance (never opened a device)
    // falls back to the defaults rather than zero or garbage.
    rn_vk handbuilt;
    memset(&handbuilt, 0, sizeof(handbuilt));
    assert(image_cache_limit(&handbuilt, 0) == floorBytes);
    assert(image_cache_limit(&handbuilt, 1) == stageFloor);
    handbuilt.cacheBytesLimit = budget;
    handbuilt.cacheStageLimit = budget / 2;
    assert(image_cache_limit(&handbuilt, 0) == budget);
    assert(image_cache_limit(&handbuilt, 1) == budget / 2);

    printf("rn_image_cache_budget_test: PASS (floor %zu MiB, rx7600 %zu MiB/%zu MiB stage, ceiling %zu MiB)\n",
        floorBytes >> 20, budget >> 20, (budget / 2) >> 20, ceiling >> 20);
    return 0;
}
