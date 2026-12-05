// SPDX-License-Identifier: BSD-3-Clause
// Host unit test for Navi 33 2 MiB huge-page PDB0 PDEs, splitting, and VMID untaint/reclaim.
#include "navi33_vm.h"

#include <cassert>
#include <cstdio>

using namespace rn_navi33::vm;

int main() {
    // 1. Huge VRAM PDE eligibility and bit layout (AMDGPU_PDE_PTE = bit 54, FRAG(9) = bits 11:7).
    assert(canMapHugeVram(0x100000ull / kPage, 512u, 0x200000ull) == false); // VA 1 MiB misaligned
    assert(canMapHugeVram(0x200000ull / kPage, 511u, 0x200000ull) == false); // < 512 pages
    assert(canMapHugeVram(0x200000ull / kPage, 512u, 0x300000ull) == false); // VRAM 3 MiB misaligned
    assert(canMapHugeVram(0x200000ull / kPage, 512u, 0x400000ull) == true);
    assert(canMapHugePrt(0x200000ull / kPage, 1024u) == true);
    assert(canMapHugePrt(0x201000ull / kPage, 1024u) == false);

    const uint64_t phys = 0x10000000ull; // 256 MiB (2 MiB aligned)
    const uint64_t hpde = hugeVramPde(phys);
    assert(isHugePde(hpde));
    assert(!isHugePrtPde(hpde));
    assert((hpde & (1ull << 54)) != 0ull);
    assert(((hpde >> 7) & 0x1full) == 9ull);
    assert((hpde & kHugeAddrMask) == phys);
    assert((hpde & 0x71ull) == 0x71ull); // VALID | EXEC | READ | WRITE

    // Splitting a 2 MiB VRAM huge PDE produces 512 exact 4 KiB VRAM leaf PTEs.
    for (uint32_t j = 0; j < kHugePages; j++) {
        const uint64_t child = splitHugePdeChildPte(hpde, j);
        assert(!isHugePde(child));
        assert(((child >> 7) & 0x1full) == 0ull);
        assert((child & 0x0000FFFFFFFFF000ull) == phys + static_cast<uint64_t>(j) * kPage);
        assert((child & 0x7full) == 0x71ull);
    }

    // 2. Huge PRT PDE layout and split equivalence.
    const uint64_t hprt = hugePrtPde();
    assert(isHugePde(hprt));
    assert(isHugePrtPde(hprt));
    assert((hprt & 1ull) == 0ull); // VALID clear
    assert((hprt & (1ull << 51)) != 0ull); // PRT set
    assert((hprt & (1ull << 55)) != 0ull); // LOG set
    const uint64_t childPrt = splitHugePdeChildPte(hprt, 17u);
    assert(!isHugePde(childPrt));
    assert(childPrt == ((1ull << 51) | (1ull << 55) | (1ull << 1) | (1ull << 2)));

    // 3. VMID taint/untaint and quarantined table page reclamation.
    VmidMux mux;
    const uint32_t s1 = mux.allocSlot();
    assert(s1 == 1u);
    mux.setRoot(s1, 0x100000ull);
    assert(mux.commitBind(s1, 3u));
    mux.taintHwVmid(3u);
    assert((mux.taintedMask() & (1u << 3)) != 0u);
    assert(!mux.commitBind(s1, 3u));
    mux.untaintHwVmid(3u);
    assert((mux.taintedMask() & (1u << 3)) == 0u);
    assert(mux.commitBind(s1, 3u));

    VmPool pool;
    const uint32_t freeStart = pool.free();
    uint32_t p0 = 0, p1 = 0;
    assert(pool.alloc(s1, &p0) && pool.alloc(s1, &p1));
    assert(pool.quarantine(s1) == 2u);
    assert(pool.quarantined() == 2u);
    assert(pool.free() == freeStart - 2u);
    assert(pool.reclaimQuarantined() == 2u);
    assert(pool.quarantined() == 0u);
    assert(pool.free() == freeStart);

    std::puts("navi33_vm_hugepage_test: ok");
    return 0;
}
