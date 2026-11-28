// SPDX-License-Identifier: BSD-3-Clause
// The CPU-visible VRAM of the Navi 33 without a GPU: the ranges of the
// window the CPU reaches that belong to nobody else.
#include "navi33_visible_pool.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace rn_navi33::visible_pool;

namespace {

// The window the CPU reaches on this card is 256 MiB, and its owners were
// measured in the boot of 2026-11-15: the console of the card is 0x7e9080
// bytes at the start of the window, the TMR of the GPU is 19 MiB at
// 0x0d100000 and the tables of the driver are the last 2 MiB.
constexpr uint64_t kVisible = 0x10000000ull;
constexpr uint64_t kConsoleBytes = 0x7e9080ull;
constexpr uint64_t kTmrOffset = 0x0d100000ull;
constexpr uint64_t kTmrBytes = 0x01300000ull;
constexpr uint64_t kLedgerOffset = 0x0fdfe000ull;
constexpr uint64_t kLedgerBytes = 0x00202000ull;

Input measured() {
    Input in{};
    in.requested = true;
    in.cpuVisibleBytes = kVisible;
    in.consoleOffset = 0;
    in.consoleBytes = kConsoleBytes;
    in.tmrOffset = kTmrOffset;
    in.tmrBytes = kTmrBytes;
    in.ledgerOffset = kLedgerOffset;
    in.ledgerBytes = kLedgerBytes;
    return in;
}

} // namespace

int main() {
    // The pool is off unless the boot asks for it.
    Input off = measured();
    off.requested = false;
    assert(inspect(off).error == Error::Disabled);
    assert(!inspect(off).mayHandOut);

    // A window that is not usable is refused.
    Input bad = measured();
    bad.cpuVisibleBytes = 0;
    assert(inspect(bad).error == Error::BadGeometry);
    bad = measured();
    bad.cpuVisibleBytes = 0x10000001ull;
    assert(inspect(bad).error == Error::BadGeometry);

    // An owner that was not measured is refused: the window is handed out
    // only when the whole of it is accounted for.
    Input unknown = measured();
    unknown.tmrBytes = 0;
    assert(inspect(unknown).error == Error::OwnerUnknown);
    unknown = measured();
    unknown.consoleBytes = 0;
    assert(inspect(unknown).error == Error::OwnerUnknown);
    unknown = measured();
    unknown.ledgerBytes = 0;
    assert(inspect(unknown).error == Error::OwnerUnknown);

    // The two gaps of the measured window: between the console and the TMR,
    // and between the TMR and the tables of the driver.
    const Report plan = inspect(measured());
    assert(plan.error == Error::Ok);
    assert(plan.mayHandOut);
    assert(plan.count == 2);
    assert(plan.range[0].offset == 0x007ea000ull);          // the console ends in the middle of a page
    assert(plan.range[0].bytes == 0x0c916000ull);
    assert(plan.range[1].offset == 0x0e400000ull);          // the TMR ends here
    assert(plan.range[1].bytes == 0x0019fe000ull);
    assert(plan.bytes == plan.range[0].bytes + plan.range[1].bytes);
    // Nothing of the window is handed out twice.
    assert(!overlaps(plan.range[0], plan.range[1]));
    // No range of the plan touches an owner of the window.
    const Range console{0, kConsoleBytes};
    const Range tmr{kTmrOffset, kTmrBytes};
    const Range ledger{kLedgerOffset, kLedgerBytes};
    assert(!overlaps(plan.range[0], console));
    assert(!overlaps(plan.range[0], tmr));
    assert(!overlaps(plan.range[1], tmr));
    assert(!overlaps(plan.range[1], ledger));
    // Every range of the plan is inside the window.
    for (uint32_t i = 0; i < plan.count; i++) {
        assert(validRange(plan.range[i].offset, plan.range[i].bytes, kVisible));
        assert(pageAligned(plan.range[i].offset));
    }

    // A window that is nothing but owners has nothing left.
    Input full = measured();
    full.consoleBytes = kVisible;
    assert(inspect(full).error == Error::NoFreeRange);

    // The owners may be in any order in the window.
    Input shuffled = measured();
    shuffled.consoleOffset = kLedgerOffset;
    shuffled.consoleBytes = kLedgerBytes;
    shuffled.ledgerOffset = 0;
    shuffled.ledgerBytes = kConsoleBytes;
    const Report same = inspect(shuffled);
    assert(same.error == Error::Ok);
    assert(same.count == 2);
    assert(same.range[0].offset == plan.range[0].offset);
    assert(same.range[0].bytes == plan.range[0].bytes);
    assert(same.range[1].offset == plan.range[1].offset);
    assert(same.range[1].bytes == plan.range[1].bytes);

    // An owner outside the window is not an owner of it.
    Input outside = measured();
    outside.tmrOffset = kVisible;
    const Report grown = inspect(outside);
    assert(grown.error == Error::Ok);
    assert(grown.count == 1);
    assert(grown.range[0].offset == 0x007ea000ull);
    assert(grown.range[0].bytes == 0x0fdfe000ull - 0x007ea000ull);

    // The hardware cursor image is an owner of the window when it was measured (kRNCursorVramOff of the
    // probe: 0x0A200000, 64 KiB): it splits the first gap and is never handed out. With cursorBytes == 0
    // it is not an owner at all.
    Input withCursor = measured();
    withCursor.cursorOffset = 0x0A200000ull;
    withCursor.cursorBytes = 0x10000ull;
    const Report split = inspect(withCursor);
    assert(split.error == Error::Ok);
    assert(split.count == 3);
    assert(split.range[0].offset == 0x007ea000ull);
    assert(split.range[0].bytes == 0x0A200000ull - 0x007ea000ull);
    assert(split.range[1].offset == 0x0A210000ull);
    assert(split.range[1].bytes == 0x0d100000ull - 0x0A210000ull);
    assert(split.range[2].offset == plan.range[1].offset);
    assert(split.range[2].bytes == plan.range[1].bytes);
    const Range cursor{0x0A200000ull, 0x10000ull};
    for (uint32_t i = 0; i < split.count; i++) assert(!overlaps(split.range[i], cursor));

    Input noCursor = measured();
    noCursor.cursorOffset = 0x0A200000ull;
    const Report samePlan = inspect(noCursor);
    assert(samePlan.count == plan.count);
    assert(samePlan.range[0].offset == plan.range[0].offset);
    assert(samePlan.range[0].bytes == plan.range[0].bytes);

    // SMU driver/tool DRAM tables (0x0C300000..0x0C340000, 256 KiB) split the post-cursor gap
    // so visible VRAM allocations can never overlap PMFW DMA transfers.
    Input withSmu = withCursor;
    withSmu.smuTableOffset = 0x0C300000ull;
    withSmu.smuTableBytes = 0x40000ull;
    const Report smuSplit = inspect(withSmu);
    assert(smuSplit.error == Error::Ok);
    assert(smuSplit.mayHandOut);
    assert(smuSplit.count == 4u);
    assert(smuSplit.range[0].offset == 0x007ea000ull);
    assert(smuSplit.range[0].bytes == 0x0A200000ull - 0x007ea000ull);
    assert(smuSplit.range[1].offset == 0x0A210000ull);
    assert(smuSplit.range[1].bytes == 0x0C300000ull - 0x0A210000ull);
    assert(smuSplit.range[2].offset == 0x0C340000ull);
    assert(smuSplit.range[2].bytes == 0x0D100000ull - 0x0C340000ull);
    assert(smuSplit.range[3].offset == 0x0E400000ull);
    assert(smuSplit.range[3].bytes == 0x0FDFEu * 4096ull - 0x0E400000ull);
    const Range smuTable{0x0C300000ull, 0x40000ull};
    for (uint32_t i = 0; i < smuSplit.count; i++) {
        assert(!overlaps(smuSplit.range[i], cursor));
        assert(!overlaps(smuSplit.range[i], smuTable));
    }

    std::printf("navi33_visible_pool: ok\n");
    return 0;
}
