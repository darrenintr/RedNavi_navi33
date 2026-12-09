// SPDX-License-Identifier: BSD-3-Clause
// Pure host tests for client close DMA teardown, BO quarantine and VM table
// retention across virtual slot reuse (ADA-034, ADA-049).
#include "navi33_vm.h"
#include "rn_client_teardown.h"
#include <cassert>

int main() {
    // Clean close: GPU idle and both unmap and VM teardown acknowledged.
    const auto clean = rn_client_teardown::decide(true, true, true);
    assert(!clean.quarantineBos && !clean.holdVmTables && !clean.taintHwVmid);
    assert(rn_client_teardown::mayChangeMappings(true));
    assert(rn_client_teardown::mayReleaseBo(true, true, true));

    // Close with DMA still in flight: quarantine BOs, hold VM tables, taint VMID.
    const auto busy = rn_client_teardown::decide(false, true, true);
    assert(busy.quarantineBos && busy.holdVmTables && busy.taintHwVmid);
    assert(!rn_client_teardown::mayChangeMappings(false));
    assert(!rn_client_teardown::mayReleaseBo(false, true, true));

    // GPU idle but unmap TLB invalidation failed: quarantine BOs and hold tables.
    const auto badUnmap = rn_client_teardown::decide(true, false, true);
    assert(badUnmap.quarantineBos && badUnmap.holdVmTables && !badUnmap.taintHwVmid);
    assert(!rn_client_teardown::mayReleaseBo(true, false, true));

    // GPU idle but VM unbind failed: quarantine BOs, hold tables, taint VMID.
    const auto badGive = rn_client_teardown::decide(true, true, false);
    assert(badGive.quarantineBos && badGive.holdVmTables && badGive.taintHwVmid);
    assert(!rn_client_teardown::mayReleaseBo(true, true, false));

    // VM pool quarantine: quarantined pages are never returned to the pool and
    // cannot be freed when a later client reuses the same virtual VM slot.
    rn_navi33::vm::PoolT<rn_navi33::vm::kMaxVms> pool;
    const uint32_t initialFree = pool.free();
    uint32_t p1 = 0, p2 = 0, p3 = 0;
    assert(pool.alloc(1, &p1));
    assert(pool.alloc(1, &p2));
    assert(pool.used(1) == 2);
    assert(pool.free() == initialFree - 2);

    const uint32_t held = pool.quarantine(1);
    assert(held == 2);
    assert(pool.used(1) == 0);
    assert(pool.quarantined() == 2);
    assert(pool.free() == initialFree - 2);

    // A future client reusing slot 1 allocates fresh pages and releasing slot 1
    // must leave the earlier quarantined pages untouched.
    assert(pool.alloc(1, &p3));
    assert(p3 != p1 && p3 != p2);
    assert(pool.used(1) == 1);
    pool.release(1);
    assert(pool.used(1) == 0);
    assert(pool.quarantined() == 2);
    assert(pool.free() == initialFree - 2);
    assert(!pool.releasePage(1, p1));
    assert(!pool.releasePage(1, p2));

    // Tainted HW VMIDs stay out of rotation across subsequent bindings (ADA-034).
    rn_navi33::vm::VmidMux mux;
    const uint32_t slotA = mux.allocSlot();
    assert(slotA == 1);
    mux.setRoot(slotA, 0x10000);
    const auto planA = mux.planBind(slotA, [](uint32_t) { return true; });
    assert(planA.status == rn_navi33::vm::MuxPlanStatus::FreeVmid);
    assert(mux.commitBind(slotA, planA.hwVmid));
    mux.taintHwVmid(planA.hwVmid);
    assert((mux.taintedMask() & (1u << planA.hwVmid)) != 0u);
    mux.releaseSlot(slotA);

    const uint32_t slotB = mux.allocSlot();
    assert(slotB == 1);
    mux.setRoot(slotB, 0x20000);
    const auto planB = mux.planBind(slotB, [](uint32_t) { return true; });
    assert(planB.status == rn_navi33::vm::MuxPlanStatus::FreeVmid);
    assert(planB.hwVmid != planA.hwVmid);
    return 0;
}
