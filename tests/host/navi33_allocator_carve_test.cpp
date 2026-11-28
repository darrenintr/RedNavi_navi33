// SPDX-License-Identifier: BSD-3-Clause
// P6.6 allocator carve + quiescence audit tests; no GPU I/O.
#include "navi33_allocator_carve.h"
#include "navi33_vram_ledger.h"
#include <cassert>
#include <cstdio>

namespace a = rn_navi33::allocator_carve;
namespace l = rn_navi33::vram_ledger;

// The range the ledger owns on this card: the pool of the table pages of the
// user VMIDs, the two probe pages and the page table of the GART.
static l::Input ledgerInput() {
    l::Input li{};
    li.requested = true;
    li.geometryVerified = true;
    li.consoleVerified = true;
    li.allocatorInactive = true;
    li.cpuVisibleBytes = 256ull << 20;
    li.console = {0, 8294528ull};
    li.vmTrees = {0x0fdfe000ull - l::kVmTreeBytes, l::kVmTreeBytes};
    li.scratch = {0x0fdfe000ull, l::kPage};
    li.dummy = {0x0fdff000ull, l::kPage};
    li.pageTable = {0x0fe00000ull, l::kPageTableBytes};
    return li;
}

static a::Input good() {
    a::Input in{};
    in.requested = true;
    in.ledgerOwned = true;
    in.reservation = {0x0fefe000ull, 0x00102000ull};
    return in;
}

int main() {
    auto in = good();
    auto r = a::inspect(in);
    assert(r.error == a::Error::Ok);
    assert(r.quiescent);
    assert(r.carveVerified);
    assert(r.beforePages == 0x3000u);
    assert(r.reservedPages == 0x102u);
    assert(r.afterPages == 0x2efeu);
    assert(r.left.offset == 0x0d000000ull);
    assert(r.left.bytes == 0x02efe000ull);
    assert(r.right.bytes == 0);
    assert(!r.mayMutateAllocator);
    assert(!r.mayWriteVram);

    in = good(); in.requested = false;
    assert(a::inspect(in).error == a::Error::Disabled);
    in = good(); in.ledgerOwned = false;
    assert(a::inspect(in).error == a::Error::NoLedger);

    in = good(); in.gpuLive = true;
    assert(a::inspect(in).error == a::Error::RuntimeBusy);
    in = good(); in.vmReady = true;
    assert(a::inspect(in).error == a::Error::RuntimeBusy);
    in = good(); in.gfxQueueOk = true;
    assert(a::inspect(in).error == a::Error::RuntimeBusy);
    in = good(); in.rednaviFramebufferReady = true;
    assert(a::inspect(in).error == a::Error::RuntimeBusy);
    in = good(); in.boCount = 1;
    assert(a::inspect(in).error == a::Error::RuntimeBusy);
    in = good(); in.vmidUsed = 1;
    assert(a::inspect(in).error == a::Error::RuntimeBusy);

    in = good(); in.pool.bytes -= 1;
    assert(a::inspect(in).error == a::Error::BadPool);
    in = good(); in.reservation.bytes -= 1;
    assert(a::inspect(in).error == a::Error::BadReservation);
    in = good(); in.reservation = {0x0cfff000ull, 0x2000ull};
    assert(a::inspect(in).error == a::Error::ReservationOutsidePool);
    in = good(); in.reservation = {0x0e000000ull, 0x100000ull};
    r = a::inspect(in);
    assert(r.error == a::Error::Ok);
    assert(r.left.bytes == 0x01000000ull);
    assert(r.right.offset == 0x0e100000ull);
    assert(r.right.bytes == 0x01f00000ull);

    // The range the ledger owns has to carve out of the visible window: it
    // starts at the pool of the table pages of the user VMIDs and ends at
    // the top of the window. A range that starts too high
    // runs past the window and the carve is refused (the boot of 0.0.88).
    const auto lr = l::inspect(ledgerInput());
    assert(lr.error == l::Error::Ok);
    assert(lr.reserved.offset == 0x0edfe000ull);
    assert(lr.reserved.bytes == lr.reservedBytes);
    in = good(); in.reservation = {lr.reserved.offset, lr.reserved.bytes};
    r = a::inspect(in);
    assert(r.error == a::Error::Ok);
    assert(r.carveVerified);
    assert(r.reservedPages == 0x1202u);
    assert(r.left.offset == 0x0d000000ull);
    assert(r.left.bytes == 0x01dfe000ull);
    assert(r.right.bytes == 0);
    in = good(); in.reservation = {0x0fefe000ull, lr.reservedBytes};
    assert(a::inspect(in).error == a::Error::ReservationOutsidePool);

    std::puts("Navi33 P6.6 allocator carve tests passed (NO GPU I/O)");
    return 0;
}
