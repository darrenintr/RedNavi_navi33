// SPDX-License-Identifier: BSD-3-Clause
// The 16 MiB pool of the table pages of the user VMIDs inside the 256 MiB
// window the CPU reaches: the reservation, the ledger, the allocator carve,
// the TMR plan and the visible-VRAM pool, fed the numbers measured on this
// card. No GPU I/O.
#include "navi33_vram_reservation.h"
#include "navi33_vram_ledger.h"
#include "navi33_allocator_carve.h"
#include "navi33_p7_tmr_plan.h"
#include "navi33_visible_pool.h"
#include <cassert>
#include <cstdio>

namespace v = rn_navi33::vram_reservation;
namespace l = rn_navi33::vram_ledger;
namespace a = rn_navi33::allocator_carve;
namespace t = rn_navi33::p7_tmr;
namespace p = rn_navi33::visible_pool;

int main() {
    // The measured geometry of this boot: a 256 MiB CPU-visible window, a
    // 1920x1080 console at its start (8294528 bytes with the 128-byte tail),
    // and the 19 MiB TMR the PSP reports.
    constexpr uint64_t kVisible = 256ull << 20;
    constexpr uint64_t kConsoleBytes = 8294528ull;
    constexpr uint64_t kTmrBytes = 0x01300000ull;   // 19922944
    constexpr uint64_t kTmrOffset = 0x0d100000ull;  // 219152384
    constexpr uint64_t kCursorOff = 0x0a200000ull;
    constexpr uint64_t kCursorBytes = 0x10000ull;

    v::Input vin{};
    vin.barPhys = 0x830000000ull;
    vin.barBytes = kVisible;
    vin.cpuVisibleBytes = kVisible;
    vin.consoleRawAddress = vin.barPhys | 1ull;
    vin.consoleRowBytes = 1920ull * 4ull;
    vin.consoleHeight = 1080;
    const auto plan = v::inspect(vin);
    assert(plan.error == v::Error::Ok);
    assert(plan.console.offset == 0 && plan.console.bytes == kConsoleBytes);
    // The pool of the table pages of the user VMIDs sits below the two probe
    // pages and the 2 MiB page table of the GART at the top of the window.
    assert(plan.vmTrees.offset == 0x0edfe000ull);
    assert(plan.vmTrees.bytes == l::kVmTreeBytes);
    assert(plan.vmTrees.offset + plan.vmTrees.bytes == plan.scratch.offset);

    l::Input lin{};
    lin.requested = lin.geometryVerified = lin.consoleVerified = true;
    lin.allocatorInactive = true;
    lin.cpuVisibleBytes = kVisible;
    lin.console = {plan.console.offset, plan.console.bytes};
    lin.pageTable = {plan.pageTable.offset, plan.pageTable.bytes};
    lin.scratch = {plan.scratch.offset, plan.scratch.bytes};
    lin.dummy = {plan.dummy.offset, plan.dummy.bytes};
    lin.vmTrees = {plan.vmTrees.offset, plan.vmTrees.bytes};
    const auto ledger = l::inspect(lin);
    assert(ledger.error == l::Error::Ok);
    assert(ledger.vmTrees.offset == 0x0edfe000ull);
    // The TMR stays where it is: the carve's free range still starts at the
    // bottom of the visible tail, so the first naturally aligned candidate is
    // unchanged, and it ends well below the grown pool.
    const uint64_t tmrEnd = kTmrOffset + kTmrBytes;
    assert(plan.vmTrees.offset > tmrEnd);

    a::Input ain{};
    ain.requested = ain.ledgerOwned = true;
    ain.reservation = {ledger.reserved.offset, ledger.reserved.bytes};
    const auto carve = a::inspect(ain);
    assert(carve.error == a::Error::Ok);
    assert(carve.carveVerified && carve.quiescent);
    assert(carve.left.offset == 0x0d000000ull);
    assert(carve.left.offset + carve.left.bytes == plan.vmTrees.offset);

    t::Input tin{};
    tin.requested = tin.tocAccepted = true;
    tin.allocatorCarveVerified = carve.carveVerified;
    tin.allocatorQuiescent = carve.quiescent;
    tin.tmrBytes = kTmrBytes;
    tin.cpuVisibleBytes = kVisible;
    tin.mcStart = 0x8000000000ull;
    tin.vramPhysBase = 0;
    tin.freeRange = {carve.left.offset, carve.left.bytes};
    tin.console = {plan.console.offset, plan.console.bytes};
    tin.priorReservation = {ledger.reserved.offset, ledger.reserved.bytes};
    const auto tmr = t::inspect(tin);
    assert(tmr.error == t::Error::Ok);
    assert(tmr.candidate.offset == kTmrOffset);
    assert(tmr.candidate.bytes == kTmrBytes);
    assert(tmr.candidate.offset + tmr.candidate.bytes <= plan.vmTrees.offset);
    assert(tmr.naturalAligned && tmr.noOverlap && tmr.ownershipVerified);

    p::Input pin{};
    pin.requested = true;
    pin.cpuVisibleBytes = kVisible;
    pin.consoleOffset = plan.console.offset;
    pin.consoleBytes = plan.console.bytes;
    pin.tmrOffset = tmr.candidate.offset;
    pin.tmrBytes = tmr.candidate.bytes;
    pin.ledgerOffset = plan.vmTrees.offset;
    pin.ledgerBytes = kVisible - plan.vmTrees.offset;
    pin.cursorOffset = kCursorOff;
    pin.cursorBytes = kCursorBytes;
    const auto pool = p::inspect(pin);
    assert(pool.error == p::Error::Ok);
    assert(pool.mayHandOut);
    // Console, then cursor, then TMR, then the tables of the driver: the
    // gaps between them are what the visible pool hands out.
    assert(pool.count == 3);
    const uint64_t consoleEnd = (kConsoleBytes + p::kPage - 1) & ~(p::kPage - 1);
    assert(pool.range[0].offset == consoleEnd);
    assert(pool.range[0].offset + pool.range[0].bytes == kCursorOff);
    assert(pool.range[1].offset == kCursorOff + kCursorBytes);
    assert(pool.range[1].offset + pool.range[1].bytes == kTmrOffset);
    assert(pool.range[2].offset + pool.range[2].bytes == plan.vmTrees.offset);
    printf("vm pool layout: vmTrees [0x%llx, 0x%llx), TMR [0x%llx, 0x%llx), "
           "visible ranges %u, last gap 0x%llx bytes\n",
           (unsigned long long)plan.vmTrees.offset,
           (unsigned long long)(plan.vmTrees.offset + plan.vmTrees.bytes),
           (unsigned long long)tmr.candidate.offset,
           (unsigned long long)tmrEnd,
           pool.count,
           (unsigned long long)pool.range[pool.count - 1].bytes);

    std::puts("Navi33 VM pool layout tests passed (NO GPU I/O)");
    return 0;
}
