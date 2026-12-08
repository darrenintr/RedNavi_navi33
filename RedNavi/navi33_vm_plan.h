#ifndef REDNAVI_NAVI33_VM_PLAN_H
#define REDNAVI_NAVI33_VM_PLAN_H
// SPDX-License-Identifier: BSD-3-Clause
// gfx1102 / GMC11 four-level GPU-VM entry planner. Host-only: does not
// allocate GPU pages, map BAR0, emit MMIO, flush TLB or own a VMID.
// Based on Linux amdgpu GMC11 PTE/PDE formats; table addresses below are
// caller-provided VRAM offsets, NOT automatically valid GPU MC addresses.
#include <stdint.h>
namespace rn_navi33 { namespace vm_plan {
constexpr uint64_t kPage = 4096ull, kVaLimit = 1ull << 47;
constexpr uint64_t kPteValid = 1ull << 0, kPteSystem = 1ull << 1,
                   kPteSnoop = 1ull << 2, kPteExecute = 1ull << 4,
                   kPteRead = 1ull << 5, kPteWrite = 1ull << 6;
constexpr uint64_t kPteVram = kPteValid | kPteExecute | kPteRead | kPteWrite;
// The memory type of the entry, in bits 50:48 (navi10_enum.h). General host
// data buffers use MTYPE_NC (0) + SNOOPED (matching Linux amdgpu GTT default
// for GPU L0/L1/L2 caching); GART/fence/explicit UC buffers use MTYPE_UC (3).
constexpr uint64_t kMtypeShift = 48, kMtypeMask = 7ull << 48,
                   kMtypeNc = 0ull, kMtypeUc = 3ull;
// Cached+snooped host memory page (MTYPE_NC = 0, rn_system_pte_nc in gfx11.cpp).
constexpr uint64_t kPteSystemNc = kPteValid | kPteSystem | kPteSnoop |
                                  kPteExecute | kPteRead | kPteWrite;
// Uncached+snooped host memory page (MTYPE_UC = 3, rn_system_pte in gfx11.cpp).
constexpr uint64_t kPteSystemUc = kPteSystemNc | (kMtypeUc << kMtypeShift);
constexpr uint64_t kAllowedPteFlags = 0x7full | kMtypeMask;
constexpr bool kHardwareWritesEnabled = false;
constexpr unsigned kEntriesPerTable = 512u;
constexpr unsigned slot(uint64_t va, unsigned level) {
    return static_cast<unsigned>((va >> (12u + level * 9u)) & 511u);
}
struct Bounds {
    uint64_t vramBytes = 0;
    uint64_t cpuVisibleBytes = 0;
    uint64_t forbiddenBegin = 0, forbiddenEnd = 0;
    bool externallyOwned = false; // assertion from future owner, NOT proven by planner
};
struct Pages {
    uint64_t pdb2 = 0, pdb1 = 0, pdb0 = 0, ptb = 0, data = 0;
};
enum class Error : uint8_t {
    Ok, NotOwned, BadVa, BadBounds, PageOutsideVram,
    ReservedOverlap, PageAlias, BadFlags
};
struct Entry { uint64_t tableByteOffset = 0, value = 0; unsigned slot = 0; };
struct Plan {
    Error error = Error::BadBounds;
    Entry writes[4]{};
    unsigned count = 0;
    unsigned vmid = 1u; // illustrative context; no VMID assignment performed
};
constexpr bool aligned(uint64_t v) { return (v & (kPage - 1u)) == 0u; }
inline Plan build(uint64_t va, const Pages &p, const Bounds &b, uint64_t flags = kPteVram) {
    Plan plan{};
    if (!b.externallyOwned) { plan.error = Error::NotOwned; return plan; }
    if (!aligned(va) || va >= kVaLimit) { plan.error = Error::BadVa; return plan; }
    if (!b.vramBytes || b.cpuVisibleBytes > b.vramBytes ||
        b.forbiddenBegin > b.forbiddenEnd || b.forbiddenEnd > b.vramBytes) {
        plan.error = Error::BadBounds; return plan;
    }
    const bool system = (flags & kPteSystem) != 0;
    const bool snooped = (flags & kPteSnoop) != 0;
    const bool hasMtype = (flags & kMtypeMask) != 0;
    if ((flags & kPteValid) == 0 || (flags & ~kAllowedPteFlags) != 0 ||
        (system ? (!snooped && !hasMtype) : (snooped || hasMtype))) {
        // Host memory pages are snooped (MTYPE_NC=0 or MTYPE_UC=3); local VRAM
        // pages carry neither SNOOPED nor a non-zero MTYPE.
        plan.error = Error::BadFlags; return plan;
    }
    const uint64_t off[5] = {p.pdb2, p.pdb1, p.pdb0, p.ptb, p.data};
    for (unsigned i = 0; i < 5u; ++i) {
        if (!aligned(off[i])) { plan.error = Error::PageOutsideVram; return plan; }
        if (i < 4u) {
            // The four tables live in VRAM. The driver writes them through
            // the index and data registers of the memory hub, and that path
            // addresses any offset of the VRAM, so they do not have to be
            // inside the window the CPU reaches.
            if (b.vramBytes < kPage || off[i] > b.vramBytes - kPage) {
                plan.error = Error::PageOutsideVram; return plan;
            }
        }
        // The reserved range is a range of the VRAM. The page the entry
        // points at is inside it only when it is a page of local VRAM; a
        // page of host memory is a bus address and is not inside the VRAM.
        const bool inVram = (i < 4u) || (flags & kPteSystem) == 0;
        if (inVram && off[i] < b.forbiddenEnd && off[i] + kPage > b.forbiddenBegin) {
            plan.error = Error::ReservedOverlap; return plan;
        }
        // The fifth address is the page the entry points at, not a table: a
        // page of local VRAM by its offset, a page of host memory by its bus
        // address (which is not inside the VRAM at all). The caller owns it,
        // and the flags say which of the two it is.
        for (unsigned j = 0; j < i; ++j) {
            if (off[i] == off[j]) { plan.error = Error::PageAlias; return plan; }
        }
    }
    for (unsigned i = 0; i < 4u; ++i) {
        const unsigned level = 3u - i;
        const unsigned entrySlot = slot(va, level);
        const uint64_t entryFlags = i == 3u ? flags : kPteValid;
        plan.writes[i] = {off[i] + 8u * entrySlot, off[i+1u] | entryFlags, entrySlot};
    }
    plan.count = 4u;
    plan.error = Error::Ok;
    return plan;
}
}} // rn_navi33::vm_plan
#endif
