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
// pages begins 4 MiB below the two probe pages under the GART table.
constexpr uint64_t kVisible = 0x10000000ull;
constexpr uint64_t kLedgerVmTrees = 0x0FAFE000ull;
constexpr uint64_t kLedgerVmTreesBytes = 0x00400000ull;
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
    // The pool of the table pages is shared by the VMIDs: a page belongs to
    // one connection at a time, and it goes back to the pool when that
    // connection gives its VMID back.
    Pool pool;
    uint32_t page = 0;
    assert(pool.alloc(1, &page) && page == 0);
    assert(pool.alloc(2, &page) && page == 1);
    assert(pool.alloc(1, &page) && page == 2);
    assert(pool.used(1) == 2 && pool.used(2) == 1);
    assert(pool.free() == kPoolPages - 3);
    // A VMID outside the pool of the connections gets nothing.
    assert(!pool.alloc(0, &page));
    assert(!pool.alloc(8, &page));
    // The pages of a VMID go back to the pool when it gives its VMID back.
    pool.release(1);
    assert(pool.used(1) == 0 && pool.used(2) == 1);
    assert(pool.free() == kPoolPages - 1);
    // The pool runs out: a connection that maps 64 MB needs 32 page tables
    // of 2 MB and the three directories above them.
    while (pool.alloc(1, &page)) {}
    assert(pool.free() == 0);
    assert(!pool.alloc(3, &page));

    // One page of a VMID goes back to the pool when the table it held is not
    // in the tree any more (checkpoint 0.0.100): a mapping that failed must
    // not take the tables of the pool with it.
    Pool pool2;
    uint32_t page2 = 0;
    assert(pool2.alloc(2, &page2) && page2 == 0);
    assert(pool2.alloc(2, &page2) && page2 == 1);
    assert(!pool2.releasePage(1, 0));            // another VMID does not own it
    assert(!pool2.releasePage(2, kPoolPages));   // no such page
    assert(pool2.releasePage(2, 1));
    assert(pool2.free() == kPoolPages - 1 && pool2.used(2) == 1);
    assert(pool2.alloc(3, &page2) && page2 == 1); // the page is handed out again
    assert(pool2.used(3) == 1 && pool2.used(2) == 1);

    // Two disjoint mappings can share a leaf. A partial unmap keeps the
    // table, while the final unmap makes it eligible for recycling.
    assert(leafRun(508, 12) == 4);
    assert(leafRun(0, 8) == 8);
    pool2.addLeafEntries(page2, kLeafEntries - 8);
    pool2.addLeafEntries(page2, 8);
    assert(!pool2.removeLeafEntries(page2, 513));
    assert(!pool2.removeLeafEntries(page2, 8));
    assert(pool2.removeLeafEntries(page2, kLeafEntries - 8));
    assert(pool2.releasePage(3, page2));
    // Allocate and reclaim beyond the old 256-table ceiling, reusing the
    // same slots for repeated texture and staging-buffer lifetimes.
    Pool churn;
    uint32_t leaves[640];
    for (unsigned round = 0; round < 4; round++) {
        for (auto &leaf : leaves) {
            assert(churn.alloc(1, &leaf));
            churn.addLeafEntries(leaf, kLeafEntries);
        }
        for (auto leaf : leaves) {
            assert(churn.removeLeafEntries(leaf, kLeafEntries));
            assert(churn.releasePage(1, leaf));
        }
        assert(churn.free() == kPoolPages);
    }

    // The pages a connection has mapped: the count goes up when a mapping
    // is made and down again when it is taken back, when it is unmapped and
    // when the connection gives its VMID back (checkpoint 0.0.101).
    Mapped mapped;
    assert(mapped.get(1) == 0);
    mapped.add(1, 16384);                    // 64 MB
    mapped.add(1, 4096);                     // 16 MB more
    assert(mapped.get(1) == 20480);
    mapped.sub(1, 4096);                     // the 16 MB are unmapped
    assert(mapped.get(1) == 16384);
    // A count that is taken back twice does not go below zero.
    mapped.sub(1, 99999);
    assert(mapped.get(1) == 0);
    // The counters of the VMIDs are apart.
    mapped.add(2, 512);
    assert(mapped.get(1) == 0 && mapped.get(2) == 512);
    // The connection is gone: it has nothing mapped any more.
    mapped.clear(2);
    assert(mapped.get(2) == 0);
    // A VMID outside the pool of the connections has no count.
    mapped.add(0, 100);
    mapped.add(8, 100);
    assert(mapped.get(0) == 0 && mapped.get(8) == 0);

    // The four tables of a VMID are four pages of the pool.
    Tree t1{};
    t1.pdb2 = kPool;
    t1.pdb1 = kPool + 4096;
    t1.pdb0 = kPool + 8192;
    t1.ptb = kPool + 12288;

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
    Tree far{};
    far.pdb2 = 0x20000000ull;
    far.pdb1 = 0x20001000ull;
    far.pdb0 = 0x20002000ull;
    far.ptb = 0x20003000ull;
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
