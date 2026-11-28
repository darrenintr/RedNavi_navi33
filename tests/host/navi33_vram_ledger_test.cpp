// SPDX-License-Identifier: BSD-3-Clause
// P6.5 software-only VRAM reservation ledger tests.
#include "navi33_vram_ledger.h"
#include <cassert>
#include <cstdio>

namespace l = rn_navi33::vram_ledger;

static l::Input good() {
    l::Input in{};
    in.requested = true;
    in.geometryVerified = true;
    in.consoleVerified = true;
    in.allocatorInactive = true;
    in.cpuVisibleBytes = 256ull << 20;
    in.console = {0, 8294528ull};
    in.scratch = {0x0fdfe000ull, l::kPage};
    in.dummy = {0x0fdff000ull, l::kPage};
    in.pageTable = {0x0fe00000ull, l::kPageTableBytes};
    in.vmTrees = {in.scratch.offset - l::kVmTreeBytes, l::kVmTreeBytes};
    return in;
}

int main() {
    auto in = good();
    auto r = l::inspect(in);
    assert(r.error == l::Error::Ok);
    assert(r.reservedBytes == l::kPageTableBytes + 8192ull + l::kVmTreeBytes);
    assert(r.ledgerOwned);
    assert(r.allocatorCarveRequired);
    // Checkpoint 0.0.88: the driver may write the range the ledger owns. The
    // gate is about the range, not about every offset of the VRAM.
    assert(r.mayWriteVram);
    assert(!r.mayInstallGartPtes);
    assert(r.vmTrees.offset == in.vmTrees.offset);
    assert(r.vmTrees.bytes == l::kVmTreeBytes);
    // The whole range the ledger owns starts at the pool of the table pages
    // of the user VMIDs and ends at the end of the page table of the GART.
    assert(r.reserved.offset == in.vmTrees.offset);
    assert(r.reserved.bytes == r.reservedBytes);
    assert(r.reserved.offset + r.reserved.bytes ==
           in.pageTable.offset + l::kPageTableBytes);

    in = good(); in.requested = false;
    assert(l::inspect(in).error == l::Error::Disabled);
    in = good(); in.geometryVerified = false;
    assert(l::inspect(in).error == l::Error::BadGeometry);
    in = good(); in.consoleVerified = false;
    assert(l::inspect(in).error == l::Error::ConsoleUnverified);
    in = good(); in.allocatorInactive = false;
    assert(l::inspect(in).error == l::Error::AllocatorActive);
    in = good(); in.pageTable.offset += l::kPage;
    assert(l::inspect(in).error == l::Error::BadCandidate);
    in = good(); in.dummy.offset += l::kPage;
    assert(l::inspect(in).error == l::Error::BadCandidate);
    in = good(); in.console = {0x0fdff000ull, 8192ull};
    assert(l::inspect(in).error == l::Error::Overlap);
    // The pool of the table pages of the user VMIDs has to sit below the page
    // table of the GART and touch the scratch page.
    in = good(); in.vmTrees.offset = in.pageTable.offset;
    assert(l::inspect(in).error == l::Error::BadCandidate);
    in = good(); in.console = {in.vmTrees.offset, 8192ull};
    assert(l::inspect(in).error == l::Error::Overlap);

    std::puts("Navi33 P6.5 VRAM ledger tests passed (NO VRAM WRITE)");
    return 0;
}
