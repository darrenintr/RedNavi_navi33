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
constexpr uint32_t kFirstSlot = 1u;
constexpr uint32_t kMaxVms = 64u;
// Reserve enough page-table pages for 4 new VM root+fence trees so one heavy
// client mapping cannot starve newly active VMs of their initial tables.
constexpr uint32_t kMapReservePages = 16u;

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

// Validates a direct CPU access of `accessBytes` (power-of-two aligned) inside
// the 16 MiB VM page-table pool [poolBase, poolBase + kPoolBytes).
constexpr bool poolDirectOffset(uint64_t poolBase, uint64_t off, uint64_t accessBytes, uint64_t *relOut) {
    if (!accessBytes || (accessBytes & (accessBytes - 1u)) != 0 || accessBytes > kPoolBytes) return false;
    if (off < poolBase) return false;
    const uint64_t rel = off - poolBase;
    if (rel > kPoolBytes - accessBytes || (off & (accessBytes - 1u)) != 0) return false;
    if (relOut) *relOut = rel;
    return true;
}

// The four tables of one VMID.
struct Tree {
    uint64_t pdb2 = 0, pdb1 = 0, pdb0 = 0, ptb = 0;
};

// The owner of every page of the pool: 0 when the page is free, otherwise
// the VM slot/VMID that took it plus one. The pool is shared, so a page belongs
// to one VM at a time and goes back to the pool when that VM is released.
template <uint32_t kMaxOwner>
class PoolT {
    static_assert(kMaxOwner + 1u < 255u, "owner_ is uint8_t with 255 reserved for quarantine");
    static constexpr uint8_t kQuarantinedOwner = 255u;
public:
    // A free page of the pool, taken for `owner`. False when the pool is empty
    // or would dip into `reservePages`.
    bool alloc(uint32_t owner, uint32_t *page, uint32_t reservePages = 0) {
        if (!page || owner < kFirstVmid || owner > kMaxOwner) return false;
        if (freePages_ <= reservePages) return false;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p]) continue;
            owner_[p] = static_cast<uint8_t>(owner + 1);
            clearPageMeta_(p);
            freePages_--;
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
    // Host-RAM 512-bit leaf occupancy bitmap: tracks occupied PTE slots without
    // reading back from write-combined BAR0 on every map/unmap page.
    uint32_t markLeafRange(uint32_t page, uint32_t first, uint32_t count) {
        if (page >= kPoolPages || first >= kLeafEntries || !count) return 0u;
        const uint32_t end = (count > kLeafEntries - first) ? kLeafEntries : (first + count);
        uint32_t added = 0u;
        uint32_t cur = first;
        while (cur < end) {
            const uint32_t word = cur >> 6;
            const uint32_t bit = cur & 63u;
            const uint32_t take = (end - cur) < (64u - bit) ? (end - cur) : (64u - bit);
            const uint64_t mask = (take == 64u) ? ~0ull : (((1ull << take) - 1ull) << bit);
            const uint64_t prev = leafOcc_[page][word];
            const uint64_t newly = mask & ~prev;
            if (newly) {
                leafOcc_[page][word] = prev | mask;
                added += static_cast<uint32_t>(__builtin_popcountll(newly));
            }
            cur += take;
        }
        if (added) leafEntries_[page] += static_cast<uint16_t>(added);
        return added;
    }
    void markAllLeafEntries(uint32_t page) {
        if (page >= kPoolPages) return;
        for (uint32_t w = 0; w < 8u; w++) leafOcc_[page][w] = ~0ull;
        leafEntries_[page] = static_cast<uint16_t>(kLeafEntries);
        frag64kMask_[page] = 0u;
    }
    bool clearLeafRange(uint32_t page, uint32_t first, uint32_t count, uint32_t *clearedOut = nullptr) {
        if (clearedOut) *clearedOut = 0u;
        if (page >= kPoolPages || first >= kLeafEntries || !count) return false;
        const uint32_t end = (count > kLeafEntries - first) ? kLeafEntries : (first + count);
        uint32_t cleared = 0u;
        uint32_t cur = first;
        while (cur < end) {
            const uint32_t word = cur >> 6;
            const uint32_t bit = cur & 63u;
            const uint32_t take = (end - cur) < (64u - bit) ? (end - cur) : (64u - bit);
            const uint64_t mask = (take == 64u) ? ~0ull : (((1ull << take) - 1ull) << bit);
            const uint64_t prev = leafOcc_[page][word];
            const uint64_t hit = prev & mask;
            if (hit) {
                leafOcc_[page][word] = prev & ~mask;
                cleared += static_cast<uint32_t>(__builtin_popcountll(hit));
            }
            cur += take;
        }
        if (clearedOut) *clearedOut = cleared;
        if (!cleared) return false;
        if (cleared >= leafEntries_[page]) {
            leafEntries_[page] = 0;
            frag64kMask_[page] = 0u;
            return true;
        }
        leafEntries_[page] -= static_cast<uint16_t>(cleared);
        return false;
    }
    bool isLeafSlotOccupied(uint32_t page, uint32_t slot) const {
        if (page >= kPoolPages || slot >= kLeafEntries) return false;
        return (leafOcc_[page][slot >> 6] & (1ull << (slot & 63u))) != 0ull;
    }
    uint16_t leafEntryCount(uint32_t page) const {
        return page < kPoolPages ? leafEntries_[page] : 0u;
    }
    // Tracks which aligned 16-entry (64 KiB) groups in a leaf PTB carry AMDGPU_PTE_FRAG(4).
    void setFrag64kGroup(uint32_t page, uint32_t group) {
        if (page < kPoolPages && group < 32u) frag64kMask_[page] |= (1u << group);
    }
    void clearFrag64kGroup(uint32_t page, uint32_t group) {
        if (page < kPoolPages && group < 32u) frag64kMask_[page] &= ~(1u << group);
    }
    bool hasFrag64kGroup(uint32_t page, uint32_t group) const {
        return page < kPoolPages && group < 32u && (frag64kMask_[page] & (1u << group)) != 0u;
    }
    uint32_t frag64kMask(uint32_t page) const {
        return page < kPoolPages ? frag64kMask_[page] : 0u;
    }
    // One page of `owner` goes back to the pool: the table it held is not
    // in the tree any more (checkpoint 0.0.100). Only the owner of the
    // page may give it back.
    bool releasePage(uint32_t owner, uint32_t page) {
        if (owner < kFirstVmid || owner > kMaxOwner || page >= kPoolPages) return false;
        if (owner_[page] != static_cast<uint8_t>(owner + 1)) return false;
        owner_[page] = 0;
        clearPageMeta_(page);
        freePages_++;
        return true;
    }
    // The pages of `owner` go back to the pool: the connection is gone and
    // its tree with it.
    void release(uint32_t owner) {
        if (owner < kFirstVmid || owner > kMaxOwner) return;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p] == static_cast<uint8_t>(owner + 1)) {
                owner_[p] = 0;
                clearPageMeta_(p);
                freePages_++;
            }
        }
    }
    // Permanently hold `owner`'s table pages against reuse when TLB invalidation
    // fails or DMA is still unconfirmed at close (ADA-049). Re-tagging prevents
    // a future client reusing the same virtual slot from freeing them.
    uint32_t quarantine(uint32_t owner) {
        if (owner < kFirstVmid || owner > kMaxOwner) return 0;
        uint32_t held = 0;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p] == static_cast<uint8_t>(owner + 1)) {
                owner_[p] = kQuarantinedOwner;
                clearPageMeta_(p);
                held++;
            }
        }
        return held;
    }
    uint32_t quarantined() const {
        uint32_t n = 0;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p] == kQuarantinedOwner) n++;
        }
        return n;
    }
    // Reclaim all quarantined table pages ONLY after a confirmed hardware queue
    // reset + global TLB invalidation guarantees no in-flight GPU DMA references them.
    uint32_t reclaimQuarantined() {
        uint32_t reclaimed = 0;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p] == kQuarantinedOwner) {
                owner_[p] = 0;
                clearPageMeta_(p);
                freePages_++;
                reclaimed++;
            }
        }
        return reclaimed;
    }
    // The pages `owner` holds, and the pages that are free.
    uint32_t used(uint32_t owner) const {
        if (owner < kFirstVmid || owner > kMaxOwner) return 0;
        uint32_t n = 0;
        for (uint32_t p = 0; p < kPoolPages; p++) {
            if (owner_[p] == static_cast<uint8_t>(owner + 1)) n++;
        }
        return n;
    }
    uint32_t free() const { return freePages_; }
    void reset() {
        for (uint32_t p = 0; p < kPoolPages; p++) {
            owner_[p] = 0;
            clearPageMeta_(p);
        }
        freePages_ = kPoolPages;
    }
private:
    void clearPageMeta_(uint32_t page) {
        leafEntries_[page] = 0;
        frag64kMask_[page] = 0u;
        for (uint32_t w = 0; w < 8u; w++) leafOcc_[page][w] = 0ull;
    }
    uint8_t owner_[kPoolPages] {0};
    uint16_t leafEntries_[kPoolPages] {0};
    uint32_t frag64kMask_[kPoolPages] {0};
    uint64_t leafOcc_[kPoolPages][8] {};
    uint32_t freePages_ = kPoolPages;
};

using Pool = PoolT<kLastVmid>;
using VmPool = PoolT<kMaxVms>;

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

// GFX11 / GMC v11 2 MiB huge-page PDB0 leaf PDE support (Linux amdgpu_vm.h):
//   AMDGPU_PDE_PTE  = bit 54 (PDE acts directly as a 2 MiB leaf PTE)
//   AMDGPU_PTE_FRAG = bits 11:7 = 9 (2^9 * 4 KiB = 2 MiB fragment size)
//   AMDGPU_PTE_PRT  = bit 51 (unbacked sparse/PRT huge range)
constexpr uint32_t kHugePages = 512u;
constexpr uint64_t kHugeBytes = static_cast<uint64_t>(kHugePages) * kPage; // 2 MiB
constexpr uint32_t kFrag64kPages = 16u;
constexpr uint64_t kFrag64kBytes = static_cast<uint64_t>(kFrag64kPages) * kPage; // 64 KiB
constexpr uint32_t kFrag64kShift = 4u; // AMDGPU_PTE_FRAG(4): 2^4 * 4 KiB = 64 KiB
constexpr uint64_t kFragMask = 0x1full << 7;
constexpr uint64_t kFrag64kBits = static_cast<uint64_t>(kFrag64kShift) << 7;
constexpr uint64_t kPdePteBit = 1ull << 54;
constexpr uint64_t kPtePrtBit = 1ull << 51;
constexpr uint64_t kPteLogBit = 1ull << 55;
constexpr uint64_t kHugeFragBits = 9ull << 7; // AMDGPU_PTE_FRAG(9)
constexpr uint64_t kHugeAddrMask = 0x0000FFFFFFE00000ull; // bits 47:21 (2 MiB aligned)

constexpr bool canMapFrag64kVram(uint64_t vaPage, uint32_t remainingPages, uint64_t vramOff) {
    return (vaPage & (kFrag64kPages - 1u)) == 0ull &&
           remainingPages >= kFrag64kPages &&
           (vramOff & (kFrag64kBytes - 1ull)) == 0ull;
}

constexpr uint64_t clearPteFrag(uint64_t pte) {
    return pte & ~kFragMask;
}

constexpr bool isHugePde(uint64_t entry) {
    return (entry & kPdePteBit) != 0ull;
}

constexpr bool isHugePrtPde(uint64_t entry) {
    return isHugePde(entry) && (entry & kPtePrtBit) != 0ull && (entry & 1ull) == 0ull;
}

constexpr bool canMapHugeVram(uint64_t vaPage, uint32_t remainingPages, uint64_t vramOff) {
    return (vaPage & (kHugePages - 1u)) == 0ull &&
           remainingPages >= kHugePages &&
           (vramOff & (kHugeBytes - 1ull)) == 0ull;
}

constexpr bool canMapHugePrt(uint64_t vaPage, uint32_t remainingPages) {
    return (vaPage & (kHugePages - 1u)) == 0ull && remainingPages >= kHugePages;
}

// 2 MiB local VRAM huge PDE: VALID | EXECUTABLE | READABLE | WRITEABLE | FRAG(9) | PDE_PTE (MTYPE_NC = 0).
constexpr uint64_t hugeVramPde(uint64_t vramOff) {
    return (vramOff & kHugeAddrMask) | 0x1ull | 0x10ull | 0x20ull | 0x40ull | kHugeFragBits | kPdePteBit;
}

// 2 MiB unbacked PRT huge PDE: PRT | LOG | SYSTEM | SNOOPED | FRAG(9) | PDE_PTE (VALID = 0).
constexpr uint64_t hugePrtPde() {
    return kPtePrtBit | kPteLogBit | (1ull << 1) | (1ull << 2) | kHugeFragBits | kPdePteBit;
}

// Expand one 4 KiB child leaf PTE when splitting a 2 MiB huge PDE into a 512-entry PTB.
constexpr uint64_t splitHugePdeChildPte(uint64_t hugeEntry, uint32_t leafIndex) {
    if (isHugePrtPde(hugeEntry)) {
        return kPtePrtBit | kPteLogBit | (1ull << 1) | (1ull << 2);
    }
    const uint64_t baseAddr = hugeEntry & kHugeAddrMask;
    const uint64_t leafAddr = baseAddr + static_cast<uint64_t>(leafIndex & (kHugePages - 1u)) * kPage;
    return (leafAddr & 0x0000FFFFFFFFF000ull) | (hugeEntry & 0x7full);
}

// The pages a connection has mapped, one counter per VM slot/VMID. The count
// goes up when a mapping is made and down again when the mapping is taken
// back, when it is unmapped and when the slot is released, so that it says
// what the connection has mapped now and not what it has mapped since it
// started (checkpoint 0.0.101).
template <uint32_t kMaxOwner>
class MappedT {
public:
    void add(uint32_t owner, uint32_t pages) {
        if (owner < kFirstVmid || owner > kMaxOwner) return;
        pages_[owner] += pages;
    }
    // The count never goes below zero: a mapping that is taken back twice
    // must not turn the count of the connection into a huge number.
    void sub(uint32_t owner, uint32_t pages) {
        if (owner < kFirstVmid || owner > kMaxOwner) return;
        pages_[owner] = pages_[owner] > pages ? pages_[owner] - pages : 0;
    }
    // The connection is gone: it has nothing mapped any more.
    void clear(uint32_t owner) {
        if (owner < kFirstVmid || owner > kMaxOwner) return;
        pages_[owner] = 0;
    }
    uint32_t get(uint32_t owner) const {
        if (owner < kFirstVmid || owner > kMaxOwner) return 0;
        return pages_[owner];
    }
private:
    uint32_t pages_[kMaxOwner + 1] {0};
};

using Mapped = MappedT<kLastVmid>;
using VmMapped = MappedT<kMaxVms>;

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

// Virtual VM slots (1..kMaxVms) multiplexed onto the 7 hardware VMIDs
// (1..kLastVmid) using LRU eviction over GPU-idle owners.
// Two-phase binding (planBind -> hardware bind/TLB inv -> commitBind) ensures
// eviction only commits once hardware invalidation has been acked.
enum class MuxPlanStatus : uint8_t {
    Invalid = 0,
    AlreadyBound,
    FreeVmid,
    EvictVmid,
    AllBusy,
    NoHwVmid,
};

struct MuxBindPlan {
    MuxPlanStatus status = MuxPlanStatus::Invalid;
    uint32_t hwVmid = 0;
    uint32_t evictedSlot = 0;
    uint64_t evictedRoot = 0;
};

class VmidMux {
    static_assert(kMaxVms <= 254u, "hwOwner_ is uint8_t");
public:
    uint32_t allocSlot() {
        for (uint32_t s = kFirstSlot; s <= kMaxVms; s++) {
            if (slotActive_[s]) continue;
            slotActive_[s] = true;
            root_[s] = 0;
            hwVmid_[s] = 0;
            lastUse_[s] = ++seq_;
            activeCount_++;
            if (activeCount_ > peakCount_) peakCount_ = activeCount_;
            return s;
        }
        return 0;
    }

    // Releases `slot` and returns any previously bound hardware VMID (0 if none).
    uint32_t releaseSlot(uint32_t slot) {
        if (slot < kFirstSlot || slot > kMaxVms || !slotActive_[slot]) return 0;
        const uint32_t prevHw = hwVmid_[slot];
        if (prevHw >= kFirstVmid && prevHw <= kLastVmid && hwOwner_[prevHw] == slot) {
            hwOwner_[prevHw] = 0;
        }
        hwVmid_[slot] = 0;
        root_[slot] = 0;
        lastUse_[slot] = 0;
        slotActive_[slot] = false;
        if (pinnedSlot_ == slot) pinnedSlot_ = 0;
        if (activeCount_ > 0) activeCount_--;
        return prevHw;
    }

    // Pin a high-priority virtual VM slot (e.g., WindowServer / display owner)
    // so LRU eviction never displaces it while other untainted VMIDs exist.
    // Pass 0 to clear the pin.
    void setPinnedSlot(uint32_t slot) {
        if (slot == 0) {
            pinnedSlot_ = 0;
            return;
        }
        if (slot >= kFirstSlot && slot <= kMaxVms && slotActive_[slot]) {
            pinnedSlot_ = slot;
        }
    }

    uint32_t pinnedSlot() const { return pinnedSlot_; }

    void setRoot(uint32_t slot, uint64_t pdb2) {
        if (slot < kFirstSlot || slot > kMaxVms || !slotActive_[slot]) return;
        root_[slot] = pdb2;
    }

    uint64_t root(uint32_t slot) const {
        if (slot < kFirstSlot || slot > kMaxVms || !slotActive_[slot]) return 0;
        return root_[slot];
    }

    uint32_t hwVmid(uint32_t slot) const {
        if (slot < kFirstSlot || slot > kMaxVms || !slotActive_[slot]) return 0;
        return hwVmid_[slot];
    }

    uint32_t ownerOfHw(uint32_t vmid) const {
        if (vmid < kFirstVmid || vmid > kLastVmid) return 0;
        return hwOwner_[vmid];
    }

    bool slotActive(uint32_t slot) const {
        return slot >= kFirstSlot && slot <= kMaxVms && slotActive_[slot];
    }

    uint32_t hwUsedMask() const {
        uint32_t mask = 0;
        for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) {
            if (hwOwner_[v] != 0) mask |= (1u << v);
        }
        return mask;
    }

    void taintHwVmid(uint32_t vmid) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return;
        taintedMask_ |= (1u << vmid);
        const uint32_t owner = hwOwner_[vmid];
        if (owner >= kFirstSlot && owner <= kMaxVms && hwVmid_[owner] == vmid) {
            hwVmid_[owner] = 0;
        }
        hwOwner_[vmid] = 0;
    }

    // Clear taint on a hardware VMID ONLY after confirmed queue reset + TLB flush.
    void untaintHwVmid(uint32_t vmid) {
        if (vmid < kFirstVmid || vmid > kLastVmid) return;
        taintedMask_ &= ~(1u << vmid);
    }

    void untaintAllHwVmids() {
        taintedMask_ = 0u;
    }

    template <typename IsIdleFn>
    MuxBindPlan planBind(uint32_t slot, IsIdleFn &&isIdle) const {
        MuxBindPlan p{};
        if (slot < kFirstSlot || slot > kMaxVms || !slotActive_[slot]) {
            p.status = MuxPlanStatus::Invalid;
            return p;
        }
        const uint32_t cur = hwVmid_[slot];
        if (cur >= kFirstVmid && cur <= kLastVmid && !(taintedMask_ & (1u << cur)) && hwOwner_[cur] == slot) {
            p.status = MuxPlanStatus::AlreadyBound;
            p.hwVmid = cur;
            return p;
        }
        uint32_t untaintedCount = 0;
        for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) {
            if (taintedMask_ & (1u << v)) continue;
            untaintedCount++;
            if (hwOwner_[v] == 0) {
                p.status = MuxPlanStatus::FreeVmid;
                p.hwVmid = v;
                return p;
            }
        }
        if (!untaintedCount) {
            p.status = MuxPlanStatus::NoHwVmid;
            return p;
        }
        uint32_t victimVmid = 0;
        uint32_t victimSlot = 0;
        uint64_t bestSeq = ~0ull;
        // Skip the pinned slot (display owner) as long as at least one other
        // untainted hardware VMID exists, preventing compositor MES TLB thrash.
        const bool skipPinned = pinnedSlot_ != 0 && pinnedSlot_ != slot && untaintedCount > 1u;
        for (uint32_t v = kFirstVmid; v <= kLastVmid; v++) {
            if (taintedMask_ & (1u << v)) continue;
            const uint32_t owner = hwOwner_[v];
            if (owner < kFirstSlot || owner > kMaxVms || !slotActive_[owner]) continue;
            if (skipPinned && owner == pinnedSlot_) continue;
            if (!isIdle(owner)) continue;
            if (victimVmid == 0 || lastUse_[owner] < bestSeq) {
                victimVmid = v;
                victimSlot = owner;
                bestSeq = lastUse_[owner];
            }
        }
        if (victimVmid != 0) {
            p.status = MuxPlanStatus::EvictVmid;
            p.hwVmid = victimVmid;
            p.evictedSlot = victimSlot;
            p.evictedRoot = root_[victimSlot];
            return p;
        }
        p.status = MuxPlanStatus::AllBusy;
        return p;
    }

    bool commitBind(uint32_t slot, uint32_t vmid) {
        if (slot < kFirstSlot || slot > kMaxVms || !slotActive_[slot]) return false;
        if (vmid < kFirstVmid || vmid > kLastVmid || (taintedMask_ & (1u << vmid))) return false;
        const uint32_t prevVmid = hwVmid_[slot];
        if (prevVmid == vmid && hwOwner_[vmid] == slot) {
            lastUse_[slot] = ++seq_;
            return true;
        }
        if (prevVmid >= kFirstVmid && prevVmid <= kLastVmid && hwOwner_[prevVmid] == slot) {
            hwOwner_[prevVmid] = 0;
        }
        const uint32_t prevOwner = hwOwner_[vmid];
        if (prevOwner >= kFirstSlot && prevOwner <= kMaxVms && prevOwner != slot) {
            if (hwVmid_[prevOwner] == vmid) hwVmid_[prevOwner] = 0;
            evictions_++;
        }
        hwOwner_[vmid] = static_cast<uint8_t>(slot);
        hwVmid_[slot] = static_cast<uint8_t>(vmid);
        lastUse_[slot] = ++seq_;
        binds_++;
        return true;
    }

    void reset() {
        for (uint32_t s = 0; s <= kMaxVms; s++) {
            slotActive_[s] = false;
            root_[s] = 0;
            hwVmid_[s] = 0;
            lastUse_[s] = 0;
        }
        for (uint32_t v = 0; v <= kLastVmid; v++) hwOwner_[v] = 0;
        seq_ = 0;
        activeCount_ = 0;
        peakCount_ = 0;
        taintedMask_ = 0;
        pinnedSlot_ = 0;
        binds_ = 0;
        evictions_ = 0;
    }

    uint32_t activeCount() const { return activeCount_; }
    uint32_t peakCount() const { return peakCount_; }
    uint64_t binds() const { return binds_; }
    uint64_t evictions() const { return evictions_; }
    uint32_t taintedMask() const { return taintedMask_; }

private:
    bool slotActive_[kMaxVms + 1] {false};
    uint64_t root_[kMaxVms + 1] {0};
    uint8_t hwVmid_[kMaxVms + 1] {0};
    uint8_t hwOwner_[kLastVmid + 1] {0};
    uint64_t lastUse_[kMaxVms + 1] {0};
    uint64_t seq_ {0};
    uint32_t activeCount_ {0};
    uint32_t peakCount_ {0};
    uint32_t taintedMask_ {0};
    uint32_t pinnedSlot_ {0};
    uint64_t binds_ {0};
    uint64_t evictions_ {0};
};

}} // namespace rn_navi33::vm
#endif
