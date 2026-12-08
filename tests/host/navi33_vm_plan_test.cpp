// SPDX-License-Identifier: BSD-3-Clause
// The page table walk of one user VMID on Navi 33, without a GPU.
//
// The addresses are the ones the native path really uses: the GART window
// starts at 0x7fff00000000, the workspace of the MES sits 512 pages above
// it (RNNativeComputeDma::kFirstGartPage) and the output buffer 180 pages
// above that. The workspace, the ring of the queue, the shader, the
// indirect buffer, the fence and the output therefore all fall into one
// page table, which is what makes the first milestone of the VM ladder
// small: three directories and one page table of VRAM.
#include "navi33_vm_plan.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace rn_navi33::vm_plan;

namespace {

constexpr uint64_t kGart = 0x7fff00000000ull;
constexpr uint64_t kWorkspace = kGart + 512ull * 4096ull;   // the workspace of the MES
constexpr uint64_t kOutput = kGart + 692ull * 4096ull;      // the buffer the GPU writes into
constexpr uint64_t kShader = kWorkspace + 0xb0000ull;        // the diagnostic shader
constexpr uint64_t kRing = kWorkspace + 0x45000ull;          // the ring of the compute queue

// The tables of one VMID, in VRAM, and the bus address of the host page
// the entry points at.
constexpr uint64_t kBus = 0x0000000123456000ull;
constexpr Pages kPages = {0x08000000ull, 0x08001000ull, 0x08002000ull,
                           0x08003000ull, kBus};

Bounds bounds() {
    Bounds b{};
    b.vramBytes = 0x20000000ull;        // 512 MiB of VRAM the tables may live in
    b.cpuVisibleBytes = 0x10000000ull;  // the part of it the CPU reaches
    b.forbiddenBegin = 0;
    b.forbiddenEnd = 0;
    b.externallyOwned = true;
    return b;
}

} // namespace

int main() {
    // The slots of the four levels: PDB2, PDB1, PDB0 and the page table.
    assert(slot(kWorkspace, 3) == 255);
    assert(slot(kWorkspace, 2) == 508);
    assert(slot(kWorkspace, 1) == 1);
    assert(slot(kOutput, 0) == 180);
    assert(slot(kShader, 0) == 176);
    assert(slot(kRing, 0) == 69);
    // Every address of the workload is in the same page table.
    assert(slot(kWorkspace, 3) == slot(kOutput, 3));
    assert(slot(kWorkspace, 2) == slot(kOutput, 2));
    assert(slot(kWorkspace, 1) == slot(kOutput, 1));

    // A page of host memory: the bus address and the memory type.
    const uint64_t systemPte = kBus | kPteSystemUc;
    const Plan plan = build(kOutput, kPages, bounds(), kPteSystemUc);
    assert(plan.error == Error::Ok);
    assert(plan.count == 4);
    // The root directory holds the one below it, and so on down to the table.
    assert(plan.writes[0].tableByteOffset == kPages.pdb2 + 8 * 255);
    assert(plan.writes[0].value == (kPages.pdb1 | kPteValid));
    assert(plan.writes[1].tableByteOffset == kPages.pdb1 + 8 * 508);
    assert(plan.writes[1].value == (kPages.pdb0 | kPteValid));
    assert(plan.writes[2].tableByteOffset == kPages.pdb0 + 8 * 1);
    assert(plan.writes[2].value == (kPages.ptb | kPteValid));
    // The page table holds the entry of the page itself.
    assert(plan.writes[3].tableByteOffset == kPages.ptb + 8 * 180);
    assert(plan.writes[3].value == systemPte);
    assert(plan.writes[3].slot == 180);

    // Cached+snooped host memory (MTYPE_NC = 0) is also valid for general GTT buffers.
    const Plan ncPlan = build(kOutput, kPages, bounds(), kPteSystemNc);
    assert(ncPlan.error == Error::Ok);
    assert(ncPlan.writes[3].value == (kBus | kPteSystemNc));

    // A page of local VRAM: no system bit, no memory type, and the entry
    // carries the offset of the page in VRAM.
    Pages vramPages = kPages;
    vramPages.data = 0x08004000ull;
    const Plan vramPlan = build(kOutput, vramPages, bounds(), kPteVram);
    assert(vramPlan.error == Error::Ok);
    assert(vramPlan.writes[3].value == (0x08004000ull | kPteVram));

    // The two forms are the only ones: a system page without a memory type
    // and a local page with one are both refused.
    assert(build(kOutput, kPages, bounds(), kPteValid | kPteSystem).error == Error::BadFlags);
    assert(build(kOutput, kPages, bounds(), kPteVram | (1ull << kMtypeShift)).error == Error::BadFlags);
    // An entry without the valid bit is no entry.
    assert(build(kOutput, kPages, bounds(), kPteExecute | kPteRead | kPteWrite).error == Error::BadFlags);
    // A memory type other than UC is still a memory type.
    assert(build(kOutput, kPages, bounds(),
                 kPteValid | kPteSystem | kPteSnoop | kPteExecute | kPteRead |
                     kPteWrite | (1ull << kMtypeShift)).error == Error::Ok);

    // The planner refuses what it cannot place.
    assert(build(kOutput, kPages, Bounds{}, kPteVram).error == Error::NotOwned);
    assert(build(1ull << 47, kPages, bounds(), kPteVram).error == Error::BadVa);
    assert(build(kOutput + 1, kPages, bounds(), kPteVram).error == Error::BadVa);
    // A table that does not fit in the VRAM it is given.
    Pages far = kPages;
    far.ptb = 0x20000000ull;
    assert(build(kOutput, far, bounds(), kPteVram).error == Error::PageOutsideVram);
    // Two tables at one address would make the walk ambiguous.
    Pages same = kPages;
    same.pdb1 = same.pdb2;
    assert(build(kOutput, same, bounds(), kPteVram).error == Error::PageAlias);

    std::printf("navi33_vm_plan: ok\n");
    return 0;
}
