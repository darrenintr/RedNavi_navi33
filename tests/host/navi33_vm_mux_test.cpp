// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#include "navi33_vm.h"
#include "navi33_vram_ledger.h"

namespace {

using namespace rn_navi33::vm;

static void test_slot_lifecycle_and_peak(void) {
    VmidMux mux;
    assert(mux.activeCount() == 0);
    assert(mux.peakCount() == 0);
    assert(mux.hwUsedMask() == 0);
    assert(mux.binds() == 0);
    assert(mux.evictions() == 0);
    assert(mux.taintedMask() == 0);

    for (uint32_t s = kFirstSlot; s <= kMaxVms; s++) {
        const uint32_t got = mux.allocSlot();
        assert(got == s);
        assert(mux.slotActive(s));
        assert(mux.hwVmid(s) == 0);
        mux.setRoot(s, 0x100000ull + static_cast<uint64_t>(s) * kPage);
        assert(mux.root(s) == 0x100000ull + static_cast<uint64_t>(s) * kPage);
        assert(mux.activeCount() == s);
        assert(mux.peakCount() == s);
    }
    assert(mux.allocSlot() == 0);

    // Releasing an unbound slot frees it without changing hwUsedMask.
    assert(mux.releaseSlot(32) == 0);
    assert(!mux.slotActive(32));
    assert(mux.root(32) == 0);
    assert(mux.activeCount() == kMaxVms - 1);
    assert(mux.peakCount() == kMaxVms);

    // Next allocSlot reuses slot 32 deterministically.
    assert(mux.allocSlot() == 32);
    assert(mux.activeCount() == kMaxVms);
    assert(mux.peakCount() == kMaxVms);
}

static void test_lazy_bind_and_lru_eviction(void) {
    VmidMux mux;
    uint32_t s[9] = {};
    for (uint32_t i = 1; i <= 8; i++) {
        s[i] = mux.allocSlot();
        assert(s[i] == i);
        mux.setRoot(s[i], 0x200000ull + i * kPage);
    }

    auto allIdle = [](uint32_t) { return true; };

    // First 7 slots fill hardware VMIDs 1..7 without eviction.
    for (uint32_t i = 1; i <= 7; i++) {
        const MuxBindPlan plan = mux.planBind(s[i], allIdle);
        assert(plan.status == MuxPlanStatus::FreeVmid);
        assert(plan.hwVmid == i);
        assert(plan.evictedSlot == 0);
        assert(mux.commitBind(s[i], plan.hwVmid));
        assert(mux.hwVmid(s[i]) == i);
        assert(mux.ownerOfHw(i) == s[i]);
    }
    assert(mux.hwUsedMask() == 0xFEu);
    assert(mux.binds() == 7);
    assert(mux.evictions() == 0);

    // Hit on slot 1 refreshes its LRU position without evicting or incrementing binds.
    const MuxBindPlan hit1 = mux.planBind(s[1], allIdle);
    assert(hit1.status == MuxPlanStatus::AlreadyBound);
    assert(hit1.hwVmid == 1);
    assert(mux.commitBind(s[1], hit1.hwVmid));
    assert(mux.binds() == 7);
    assert(mux.evictions() == 0);

    // Binding 8th slot must evict slot 2 (oldest LRU), not slot 1.
    const MuxBindPlan p8 = mux.planBind(s[8], allIdle);
    assert(p8.status == MuxPlanStatus::EvictVmid);
    assert(p8.evictedSlot == s[2]);
    assert(p8.hwVmid == 2);
    assert(mux.commitBind(s[8], p8.hwVmid));
    assert(mux.hwVmid(s[2]) == 0);
    assert(mux.hwVmid(s[8]) == 2);
    assert(mux.ownerOfHw(2) == s[8]);
    assert(mux.binds() == 8);
    assert(mux.evictions() == 1);
}

static void test_busy_skips_and_all_busy(void) {
    VmidMux mux;
    for (uint32_t i = 1; i <= 8; i++) {
        assert(mux.allocSlot() == i);
        mux.setRoot(i, 0x300000ull + i * kPage);
    }
    auto allIdle = [](uint32_t) { return true; };
    for (uint32_t i = 1; i <= 7; i++) {
        const MuxBindPlan p = mux.planBind(i, allIdle);
        assert(mux.commitBind(i, p.hwVmid));
    }

    // Slots 1 and 2 are GPU-busy, so slot 8 must skip them and evict oldest idle slot 3.
    bool busy[kMaxVms + 1] = {false};
    busy[1] = true;
    busy[2] = true;
    auto isIdle = [&busy](uint32_t owner) { return !busy[owner]; };

    const MuxBindPlan p8 = mux.planBind(8, isIdle);
    assert(p8.status == MuxPlanStatus::EvictVmid);
    assert(p8.hwVmid == 3);
    assert(p8.evictedSlot == 3);
    assert(mux.commitBind(8, p8.hwVmid));

    // Mark every current HW VMID owner busy -> planBind(3) returns AllBusy without mutating state.
    for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) busy[mux.ownerOfHw(v)] = true;
    const MuxBindPlan waitPlan = mux.planBind(3, isIdle);
    assert(waitPlan.status == MuxPlanStatus::AllBusy);
    assert(waitPlan.hwVmid == 0);
    assert(mux.hwVmid(3) == 0);
    assert(mux.hwUsedMask() == 0xFEu);

    // Releasing a bound slot returns its HW VMID and frees that HW VMID.
    assert(mux.releaseSlot(8) == 3);
    assert(mux.ownerOfHw(3) == 0);
    assert((mux.hwUsedMask() & (1u << 3)) == 0);
}

static void test_taint_exclusion(void) {
    VmidMux mux;
    for (uint32_t i = 1; i <= 7; i++) {
        assert(mux.allocSlot() == i);
        const MuxBindPlan p = mux.planBind(i, [](uint32_t) { return true; });
        assert(mux.commitBind(i, p.hwVmid));
    }

    mux.taintHwVmid(4);
    assert((mux.taintedMask() & (1u << 4)) != 0);
    assert(mux.ownerOfHw(4) == 0);
    assert(mux.hwVmid(4) == 0);
    assert(!mux.commitBind(4, 4));

    // Rebinding slot 4 must skip tainted HW VMID 4 and pick an untainted victim.
    const MuxBindPlan p4 = mux.planBind(4, [](uint32_t) { return true; });
    assert(p4.status == MuxPlanStatus::EvictVmid);
    assert(p4.hwVmid != 4);

    // Taint all remaining HW VMIDs -> NoHwVmid.
    for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) mux.taintHwVmid(v);
    assert(mux.hwUsedMask() == 0);
    const MuxBindPlan none = mux.planBind(1, [](uint32_t) { return true; });
    assert(none.status == MuxPlanStatus::NoHwVmid);
}

static void test_vm_pool_reserve_and_vm_mapped(void) {
    VmPool pool;
    assert(pool.free() == kPoolPages);

    uint32_t page = 0;
    for (uint32_t i = 0; i < kPoolPages - kMapReservePages; i++) {
        assert(pool.alloc(1, &page, kMapReservePages));
    }
    assert(pool.free() == kMapReservePages);
    assert(!pool.alloc(1, &page, kMapReservePages));

    // Reserve bypass allows a newly active VM slot (including slot 64) to obtain its initial tables.
    for (uint32_t i = 0; i < kMapReservePages; i++) {
        assert(pool.alloc(64, &page, 0));
    }
    assert(pool.free() == 0);
    assert(!pool.alloc(64, &page, 0));

    pool.release(64);
    assert(pool.free() == kMapReservePages);
    pool.release(1);
    assert(pool.free() == kPoolPages);

    VmMapped mapped;
    mapped.add(1, 5);
    mapped.add(64, 10);
    mapped.sub(64, 3);
    assert(mapped.get(1) == 5);
    assert(mapped.get(64) == 7);
    mapped.sub(64, 100);
    assert(mapped.get(64) == 0);
    mapped.clear(1);
    assert(mapped.get(1) == 0);
    mapped.add(0, 9);
    mapped.add(kMaxVms + 1, 9);
    assert(mapped.get(0) == 0);
    assert(mapped.get(kMaxVms + 1) == 0);
}

static void test_vm_pool_direct_offset(void) {
    constexpr uint64_t kPoolBase = 0x0edfe000ull;
    uint64_t rel = 999;

    assert(poolDirectOffset(kPoolBase, kPoolBase, 8, &rel) && rel == 0);
    assert(poolDirectOffset(kPoolBase, kPoolBase + kPoolBytes - 8, 8, &rel) && rel == kPoolBytes - 8);
    assert(poolDirectOffset(kPoolBase, kPoolBase + kPoolBytes - kPage, kPage, &rel) && rel == kPoolBytes - kPage);

    // Unaligned, underflow, overflow, wraparound, and invalid sizes are rejected.
    assert(!poolDirectOffset(kPoolBase, kPoolBase + 4, 8, &rel));
    assert(!poolDirectOffset(kPoolBase, kPoolBase + kPage / 2, kPage, &rel));
    assert(!poolDirectOffset(kPoolBase, kPoolBase - 8, 8, &rel));
    assert(!poolDirectOffset(kPoolBase, kPoolBase + kPoolBytes, 8, &rel));
    assert(!poolDirectOffset(kPoolBase, kPoolBase + kPoolBytes - 4, 8, &rel));
    assert(!poolDirectOffset(kPoolBase, UINT64_MAX - 7, 8, &rel));
    assert(!poolDirectOffset(kPoolBase, kPoolBase, 0, &rel));
    assert(!poolDirectOffset(kPoolBase, kPoolBase, 12, &rel));
    assert(!poolDirectOffset(kPoolBase, kPoolBase, kPoolBytes * 2, &rel));
}

static void test_gart_pt_byte_offset(void) {
    using namespace rn_navi33::vram_ledger;
    uint64_t off = 999;
    constexpr uint32_t kNumPtes = static_cast<uint32_t>(kPageTableBytes / 8ull);

    assert(gartPtByteOffset(0, &off) && off == 0);
    assert(gartPtByteOffset(kNumPtes - 1, &off) && off == kPageTableBytes - 8ull);
    assert(gartPtByteOffset(1, nullptr));
    assert(!gartPtByteOffset(kNumPtes, &off));
    assert(!gartPtByteOffset(UINT32_MAX, &off));
}

static void test_pinned_slot_protection(void) {
    VmidMux mux;
    for (uint32_t i = 1; i <= 8; i++) {
        assert(mux.allocSlot() == i);
        mux.setRoot(i, 0x400000ull + i * kPage);
    }
    auto allIdle = [](uint32_t) { return true; };
    for (uint32_t i = 1; i <= 7; i++) {
        const MuxBindPlan p = mux.planBind(i, allIdle);
        assert(p.status == MuxPlanStatus::FreeVmid);
        assert(mux.commitBind(i, p.hwVmid));
    }
    // Pin slot 1 (oldest LRU): binding slot 8 must skip slot 1 and evict slot 2.
    mux.setPinnedSlot(1);
    assert(mux.pinnedSlot() == 1);
    const MuxBindPlan p8 = mux.planBind(8, allIdle);
    assert(p8.status == MuxPlanStatus::EvictVmid);
    assert(p8.evictedSlot == 2);
    assert(p8.hwVmid == 2);
    assert(mux.commitBind(8, p8.hwVmid));
    assert(mux.hwVmid(1) == 1);

    // When all non-pinned VMIDs are GPU-busy and only pinned slot 1 is idle,
    // planBind must return AllBusy rather than evicting the display owner.
    bool busy[kMaxVms + 1] = {false};
    for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) {
        const uint32_t owner = mux.ownerOfHw(v);
        if (owner != 1) busy[owner] = true;
    }
    auto isIdle = [&busy](uint32_t owner) { return !busy[owner]; };
    const MuxBindPlan wait = mux.planBind(2, isIdle);
    assert(wait.status == MuxPlanStatus::AllBusy);
    assert(mux.hwVmid(1) == 1);

    // If every other HW VMID is tainted (only 1 untainted VMID left), fallback
    // still allows eviction to prevent permanent starvation.
    for (uint32_t v = 2; v <= kLastVmid; v++) mux.taintHwVmid(v);
    const MuxBindPlan lastResort = mux.planBind(2, allIdle);
    assert(lastResort.status == MuxPlanStatus::EvictVmid);
    assert(lastResort.hwVmid == 1);
    assert(lastResort.evictedSlot == 1);

    // Releasing the pinned slot clears the pin automatically.
    assert(mux.releaseSlot(1) == 1);
    assert(mux.pinnedSlot() == 0);
}

} // namespace

int main(void) {
    test_slot_lifecycle_and_peak();
    test_lazy_bind_and_lru_eviction();
    test_busy_skips_and_all_busy();
    test_taint_exclusion();
    test_pinned_slot_protection();
    test_vm_pool_reserve_and_vm_mapped();
    test_vm_pool_direct_offset();
    test_gart_pt_byte_offset();
    printf("navi33_vm_mux_test: PASS (64 slots / 7 HW VMIDs, LRU, pin, busy wait, taint, reserve, direct_pt)\n");
    return 0;
}
