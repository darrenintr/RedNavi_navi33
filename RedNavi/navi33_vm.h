// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_VM_H
#define REDNAVI_NAVI33_VM_H
// SPDX-License-Identifier: BSD-3-Clause
//
// The user VM of the Navi 33: a VMID per connection, a four-level page table
// tree of its own in VRAM, and the entries the connection maps.
//
// Host-only: it computes the places and the values. It never touches a
// register, never writes a page of VRAM and never hands out a VMID.
//
// The shape is the one Linux gives the DRM path:
//   - VMID 0 is the system VM and holds the GART window;
//   - a process takes a VMID from the pool of 1 to 7. The pool from the
//     eighth on belongs to the user queues of the KFD and the MES
//     (gmc_v11_0.c: "VMID 0 is reserved for System, amdgpu graphics/compute
//     will use VMIDs 1-7, amdkfd will use VMIDs 8-15");
//   - the tree of a VMID is PDB2, PDB1, PDB0 and a page table per 2 MB over
//     the 48-bit space, 512 entries of 8 bytes per level
//     (amdgpu_vm_adjust_size(256 TB, 9, 3, 48));
//   - the VMID of a dispatch travels in the INDIRECT_BUFFER packet, in the
//     bits 27 to 24 of its control dword (gfx_v11_0.c:
//     INDIRECT_BUFFER_VALID | ib->length_dw | (vmid << 24));
//   - the memory of the queue itself (the ring, the end-of-pipe buffer, the
//     doorbell) stays in the GART window and is fetched with VMID 0
//     (mqd->cp_hqd_vmid = 0).
//
// The tables live in the range the VRAM ledger owns for them, below the
// page table of the GART, above the console and inside the window
// the CPU reaches. They are written through the index and data registers of
// the memory hub (rn_vram_wr32), which address any offset of the VRAM; that
// path is proven on this card, the IP discovery table is read through it at
// every boot and the SDMA test writes and reads back through it.
#include <stdint.h>

#include "navi33_vm_plan.h"
#include "navi33_vram_ledger.h"

namespace rn_navi33 { namespace vm {

constexpr uint64_t kPage = 4096ull;
constexpr uint32_t kFirstVmid = 1u;
constexpr uint32_t kLastVmid = 7u;

// PDB2, PDB1, PDB0 and the page table of the window.
constexpr unsigned kTablesPerVmid = 4u;
// The pool of the table pages is shared by the VMIDs, the way Linux takes the
// tables of a process from the pool of the device and gives them back when
// the process is gone (amdgpu_vm_ptb_alloc, amdgpu_vm_ptb_free). One
// connection that maps 64 MB needs 32 page tables of 2 MB and the three
// directories above them, so the pool has to hold more than the tables of one
// connection.
constexpr uint64_t kPoolBytes = vram_ledger::kVmTreeBytes;
constexpr uint32_t kPoolPages = kPoolBytes / kPage;
constexpr uint32_t kLeafEntries = 512;

constexpr uint32_t leafRun(uint32_t first, uint32_t remaining) {
    const uint32_t available = kLeafEntries - first;
    return remaining < available ? remaining : available;
}

// The pool of the table pages is the range the VRAM ledger owns for the trees
// of the user VMIDs, checked by the ledger against the boot console.
// The caller passes the offset of that range and its size; the pool of every
// VMID has to fit into it, and the offset has to be a page.
constexpr bool poolFits(uint64_t ledgerOffset, uint64_t ledgerBytes) {
    return (ledgerOffset & (kPage - 1u)) == 0u && ledgerBytes >= kPoolBytes;
}

// The four tables of one VMID.
struct Tree {
    uint64_t pdb2 = 0, pdb1 = 0, pdb0 = 0, ptb = 0;
};

// The owner of every page of the pool: 0 when the page is free, otherwise
// the VMID that took it plus one. The pool is shared, so a page belongs to
// one connection at a time and goes back to the pool when that connection
// gives its VMID back.
class Pool {
public:
    // A free page of the pool, taken for the VMID. False when the pool is
    // empty.
    bool alloc(uint32_t vmid, uint32_t *page) {
        if (!page || vmid < kFirstVmid || vmid > kLastVmid) return false;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p]) continue;
            owner_[p] = static_cast<uint8_t>(vmid + 1);
            leafEntries_[p] = 0;
            *page = p;
            return true;
        }
        return false;
    }
    // The client rejects overlapping VA mappings. Only PTEs actually written
    // by a mapping contribute to the leaf count, including partial mappings.
    void addLeafEntries(uint32_t page, uint32_t entries) {
        leafEntries_[page] += static_cast<uint16_t>(entries);
    }
    bool removeLeafEntries(uint32_t page, uint32_t entries) {
        uint16_t &used = leafEntries_[page];
        if (entries > used) return false;
        used -= static_cast<uint16_t>(entries);
        return used == 0;
    }
    // One page of the VMID goes back to the pool: the table it held is not
    // in the tree any more (checkpoint 0.0.100). Only the VMID that owns the
    // page may give it back.
    bool releasePage(uint32_t vmid, uint32_t page) {
        if (vmid < kFirstVmid || vmid > kLastVmid || page >= kPoolPages) return false;
        if (owner_[page] != static_cast<uint8_t>(vmid + 1)) return false;
        owner_[page] = 0;
        return true;
    }
    // The pages of the VMID go back to the pool: the connection is gone and
    // its tree with it.
    void release(uint32_t vmid) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p] == static_cast<uint8_t>(vmid + 1)) owner_[p] = 0;
        }
    }
    // The pages the VMID holds, and the pages that are free.
    uint32_t used(uint32_t vmid) const {
        if (vmid < kFirstVmid || vmid > kLastVmid) return 0;
        uint32_t n = 0;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p] == static_cast<uint8_t>(vmid + 1)) n++;
        }
        return n;
    }
    uint32_t free() const {
        uint32_t n = 0;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (!owner_[p]) n++;
        }
        return n;
    }
    void reset() {
        for (uint32_t p = 0; p < kPoolPages; p++) owner_[p] = 0;
    }
private:
    uint8_t owner_[kPoolPages] {0};
    uint16_t leafEntries_[kPoolPages] {0};
};

// The pages the planner takes: the four tables and the page the entry points
// at. The planner keeps them apart (PageAlias) and inside the VRAM.
constexpr vm_plan::Pages pagesOf(const Tree &t, uint64_t dataPage) {
    vm_plan::Pages p{};
    p.pdb2 = t.pdb2;
    p.pdb1 = t.pdb1;
    p.pdb0 = t.pdb0;
    p.ptb = t.ptb;
    p.data = dataPage;
    return p;
}

// The entry of one page inside the page table of a window: the offset of the
// slot and the slot itself. The value is the address of the page with the
// flags of its kind (a host page carries its bus address, a page of local
// VRAM its offset).
constexpr vm_plan::Entry pteSlot(const vm_plan::Pages &p, uint64_t va) {
    vm_plan::Entry e{};
    const unsigned s = vm_plan::slot(va, 0);
    e.tableByteOffset = p.ptb + 8ull * s;
    e.slot = s;
    return e;
}

// A directory entry: the offset of the next table with the valid bit, the way
// Linux writes it (amdgpu_vm_pde_update: the address of the next table with
// bit 0 set).
constexpr uint64_t directoryEntry(uint64_t nextTable) { return nextTable | 1ull; }

// The pages a connection has mapped, one counter per VMID. The count
// goes up when a mapping is made and down again when the mapping is taken
// back, when it is unmapped and when the connection gives its VMID back, so
// that it says what the connection has mapped now and not what it has
// mapped since it started (checkpoint 0.0.101).
class Mapped {
public:
    void add(uint32_t vmid, uint32_t pages) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return;
        pages_[vmid] += pages;
    }
    // The count never goes below zero: a mapping that is taken back twice
    // must not turn the count of the connection into a huge number.
    void sub(uint32_t vmid, uint32_t pages) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return;
        pages_[vmid] = pages_[vmid] > pages ? pages_[vmid] - pages : 0;
    }
    // The connection is gone: it has nothing mapped any more.
    void clear(uint32_t vmid) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return;
        pages_[vmid] = 0;
    }
    uint32_t get(uint32_t vmid) const {
        if (vmid < kFirstVmid || vmid > kLastVmid) return 0;
        return pages_[vmid];
    }
private:
    uint32_t pages_[kLastVmid + 1] {0};
};

// The lease of the VMIDs: seven of them, one per connection, the way the id
// manager of Linux hands them to the processes.
class Lease {
public:
    bool take(uint32_t vmid) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return false;
        if (used_ & (1u << vmid)) return false;
        used_ |= (1u << vmid);
        return true;
    }
    void give(uint32_t vmid) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return;
        used_ &= ~(1u << vmid);
    }
    bool taken(uint32_t vmid) const {
        return vmid >= kFirstVmid && vmid <= kLastVmid && (used_ & (1u << vmid)) != 0;
    }
    uint32_t used() const { return used_; }
private:
    uint32_t used_ = 0;
};

}} // namespace rn_navi33::vm
#endif
