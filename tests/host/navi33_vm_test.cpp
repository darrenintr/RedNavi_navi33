// SPDX-License-Identifier: BSD-3-Clause
// The user VM of the Navi 33 without a GPU: the pool of the table pages,
// the tree of a VMID, the entries of a page and the lease of the VMIDs.
#include "navi33_vm.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace rn_navi33::vm;
using rn_navi33::vm_plan::Bounds;
using rn_navi33::vm_plan::Error;
using rn_navi33::vm_plan::kPteSystemUc;
using rn_navi33::vm_plan::kPteValid;
using rn_navi33::vm_plan::kPteVram;
using rn_navi33::vm_plan::Pages;
using rn_navi33::vm_plan::slot;

namespace {

// The window the CPU reaches on this card is 256 MiB. The pool of the table
// pages is the range the VRAM ledger owns for the trees of the user VMIDs: a
// mebibyte below the page table of the GART, at 0x0FDFE000 on this card.
constexpr uint64_t kVisible = 0x10000000ull;
constexpr uint64_t kLedgerVmTrees = 0x0FDFE000ull;
constexpr uint64_t kLedgerVmTreesBytes = 0x00100000ull;
constexpr uint64_t kPool = kLedgerVmTrees;
constexpr uint64_t kBus = 0x0000000123456000ull;

// The address of the workspace of the native path: it is in the GART window
// at 0x7fff00000000, and the walk of the four levels gives the slots of the
// test of the plan.
constexpr uint64_t kWorkspace = 0x7fff00200000ull;
constexpr uint64_t kOutput = 0x7fff002b4000ull;

Bounds bounds() {
    Bounds b{};
    b.vramBytes = 0x20000000ull;        // 512 MiB of VRAM
    b.cpuVisibleBytes = kVisible;
    b.forbiddenBegin = 0;
    b.forbiddenEnd = 0;
    b.externallyOwned = true;
    return b;
}

} // namespace

int main() {
    // The pool is the range the ledger owns, and the pool of every VMID has
    // to fit into it.
    assert(poolFits(kLedgerVmTrees, kLedgerVmTreesBytes));
    assert(!poolFits(kLedgerVmTrees + 4, kLedgerVmTreesBytes));   // not page aligned
    assert(!poolFits(kLedgerVmTrees, kPoolBytes - 1));           // too small
    assert(poolFits(kLedgerVmTrees, kPoolBytes));                // exactly enough
    // The four tables of a VMID are four pages of the pool of that VMID, and
    // the VMIDs do not share a page.
    const Tree t1 = treeAt(kPool, 1);
    const Tree t2 = treeAt(kPool, 2);
    assert(t1.pdb2 == kPool);
    assert(t1.pdb1 == kPool + 4096);
    assert(t1.pdb0 == kPool + 8192);
    assert(t1.ptb == kPool + 12288);
    assert(t2.pdb2 == kPool + kPoolPagesPerVmid * 4096);
    // A VMID outside the pool has no tree.
    assert(treeAt(kPool, 0).pdb2 == 0);
    assert(treeAt(kPool, 8).pdb2 == 0);

    // A directory entry is the offset of the next table with the valid bit.
    assert(directoryEntry(t1.pdb1) == (t1.pdb1 | kPteValid));
    assert((directoryEntry(t1.pdb1) & kPteValid) != 0);

    // The plan of one address: the three directories and the entry of the
    // page itself.
    const Pages pages = pagesOf(t1, kBus);
    assert(pages.pdb2 == t1.pdb2 && pages.ptb == t1.ptb && pages.data == kBus);
    const rn_navi33::vm_plan::Plan plan =
        rn_navi33::vm_plan::build(kOutput, pages, bounds(), kPteSystemUc);
    assert(plan.error == Error::Ok);
    assert(plan.count == 4);
    assert(plan.writes[0].tableByteOffset == t1.pdb2 + 8 * slot(kOutput, 3));
    assert(plan.writes[0].value == (t1.pdb1 | kPteValid));
    assert(plan.writes[1].tableByteOffset == t1.pdb1 + 8 * slot(kOutput, 2));
    assert(plan.writes[1].value == (t1.pdb0 | kPteValid));
    assert(plan.writes[2].tableByteOffset == t1.pdb0 + 8 * slot(kOutput, 1));
    assert(plan.writes[2].value == (t1.ptb | kPteValid));
    assert(plan.writes[3].tableByteOffset == t1.ptb + 8 * slot(kOutput, 0));
    assert(plan.writes[3].value == (kBus | kPteSystemUc));

    // The slot of a page inside the page table of the window.
    const rn_navi33::vm_plan::Entry e = pteSlot(pages, kOutput);
    assert(e.tableByteOffset == t1.ptb + 8 * 180);
    assert(e.slot == 180);
    // The workspace and the output share the page table: they are 180 pages
    // apart in one window of 2 MB.
    assert(slot(kWorkspace, 3) == slot(kOutput, 3));
    assert(slot(kWorkspace, 2) == slot(kOutput, 2));
    assert(slot(kWorkspace, 1) == slot(kOutput, 1));

    // The tables may sit above the window the CPU reaches: the driver writes
    // them through the memory hub, which addresses any offset of the VRAM.
    Tree far = treeAt(0x20000000ull, 1);
    const Pages farPages = pagesOf(far, kBus);
    Bounds farBounds = bounds();
    farBounds.vramBytes = 0x40000000ull;
    assert(rn_navi33::vm_plan::build(kOutput, farPages, farBounds, kPteSystemUc).error == Error::Ok);
    // But they have to be inside the VRAM.
    Bounds small = bounds();
    small.vramBytes = 0x10000000ull;
    assert(rn_navi33::vm_plan::build(kOutput, farPages, small, kPteSystemUc).error == Error::PageOutsideVram);
    // Two tables at one address would make the walk ambiguous.
    Pages same = pagesOf(t1, kBus);
    same.pdb1 = same.pdb2;
    assert(rn_navi33::vm_plan::build(kOutput, same, bounds(), kPteSystemUc).error == Error::PageAlias);

    // The lease of the VMIDs: seven of them, one per connection.
    Lease lease;
    for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) assert(lease.take(v));
    assert(lease.used() == 0xfe);
    assert(!lease.take(1));                      // already taken
    assert(lease.taken(7) && !lease.taken(8));
    lease.give(3);
    assert(!lease.taken(3));
    assert(lease.take(3));
    // The pool of the userspace is 1 to 7: the eighth on belongs to the user
    // queues of the KFD and the MES.
    assert(!lease.take(0));
    assert(!lease.take(8));

    std::printf("navi33_vm: ok\n");
    return 0;
}
