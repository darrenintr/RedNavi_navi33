// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include <assert.h>
#include <stdio.h>

#include "rn_sync_order.h"

namespace {

using namespace rn_sync_order;

void testRingDecoding() {
    assert(seqRing(1u) == kRingCompute);
    assert(seqRing(0x3fffffffu) == kRingCompute);
    assert(seqRing(0x40000001u) == kRingSdma);
    assert(seqRing(0x7fffffffu) == kRingSdma);
    assert(seqRing(0x80000001u) == kRingGfx);
    assert(seqRing(0xbfffffffu) == kRingGfx);
    assert(seqRing(0xc0000001u) == kRingVcn);
    assert(seqRing(0xffffffffu) == kRingVcn);
}

void testBinaryDecisions() {
    // Already signaled/done -> Done regardless of ring.
    assert(decideBinaryWait(true, 0u, kRingGfx) == SubmitWaitAction::Done);
    assert(decideBinaryWait(true, 0xc0000005u, kRingGfx) == SubmitWaitAction::Done);

    // Unattached binary syncobj -> WaitForAttach.
    assert(decideBinaryWait(false, 0u, kRingGfx) == SubmitWaitAction::WaitForAttach);

    // Same-ring attached -> SameRingOrdered (zero CPU wait).
    assert(decideBinaryWait(false, 7u, kRingCompute) == SubmitWaitAction::SameRingOrdered);
    assert(decideBinaryWait(false, 0x40000005u, kRingSdma) == SubmitWaitAction::SameRingOrdered);
    assert(decideBinaryWait(false, 0x80000009u, kRingGfx) == SubmitWaitAction::SameRingOrdered);
    assert(decideBinaryWait(false, 0xc0000003u, kRingVcn) == SubmitWaitAction::SameRingOrdered);

    // Cross-ring attached -> WaitForCompletion (must wait on CPU).
    assert(decideBinaryWait(false, 0x80000009u, kRingCompute) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x40000005u, kRingCompute) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x40000005u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x80000009u, kRingSdma) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 7u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0xc0000003u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideBinaryWait(false, 0x80000009u, kRingVcn) == SubmitWaitAction::WaitForCompletion);
}

void testTimelineDecisions() {
    // Already satisfied.
    assert(decideTimelineWait(true, 5u, nullptr, 0u, kRingGfx) == SubmitWaitAction::Done);

    // Empty / only lower points attached -> WaitForAttach.
    const PendingEntry low[] = {{2u, 0x80000001u, 0u}, {4u, 0x80000002u, 0u}};
    assert(decideTimelineWait(false, 5u, nullptr, 0u, kRingGfx) == SubmitWaitAction::WaitForAttach);
    assert(decideTimelineWait(false, 5u, low, 2u, kRingGfx) == SubmitWaitAction::WaitForAttach);

    // Exact point on same ring -> SameRingOrdered.
    const PendingEntry mixed[] = {
        {3u, 0xc0000001u, 0u}, // VCN
        {5u, 0x80000010u, 0u}, // GFX (earliest >= 5)
        {8u, 0xc0000002u, 0u}, // VCN (later than 5)
    };
    assert(decideTimelineWait(false, 5u, mixed, 3u, kRingGfx) == SubmitWaitAction::SameRingOrdered);
    assert(decideTimelineWait(false, 5u, mixed, 3u, kRingVcn) == SubmitWaitAction::WaitForCompletion);

    // Waiting for 6 picks earliest >= 6, which is 8 on VCN.
    assert(decideTimelineWait(false, 6u, mixed, 3u, kRingGfx) == SubmitWaitAction::WaitForCompletion);
    assert(decideTimelineWait(false, 6u, mixed, 3u, kRingVcn) == SubmitWaitAction::SameRingOrdered);

    // Waiting for 4 picks earliest >= 4, which is 5 on GFX (unsorted input order).
    const PendingEntry unsorted[] = {
        {9u, 0xc0000003u, 0u},
        {5u, 0x80000020u, 0u},
    };
    assert(decideTimelineWait(false, 4u, unsorted, 2u, kRingGfx) == SubmitWaitAction::SameRingOrdered);
    assert(decideTimelineWait(false, 4u, unsorted, 2u, kRingCompute) == SubmitWaitAction::WaitForCompletion);

    // Zero-seq entries are ignored.
    const PendingEntry zeroSeq[] = {{5u, 0u, 0u}};
    assert(decideTimelineWait(false, 5u, zeroSeq, 1u, kRingGfx) == SubmitWaitAction::WaitForAttach);

    // Equal points from different owners keep the first valid attachment.
    const PendingEntry tied[] = {
        {UINT64_MAX, 0u, 1u}, {UINT64_MAX, 0xc0000001u, 2u}, {UINT64_MAX, 0x80000001u, 3u},
    };
    assert(decideTimelineWait(false, UINT64_MAX, tied, 3, kRingVcn) == SubmitWaitAction::SameRingOrdered);
    assert(decideTimelineWait(false, UINT64_MAX, tied, 3, kRingGfx) == SubmitWaitAction::WaitForCompletion);
}

void testTimelineRetirement() {
    PendingEntry entries[] = {
        {4, 0x80000001u, 9}, {22, 0x80000001u, 7},
        {18, 0xc0000002u, 3}, {7, 0x40000003u, 7},
    };
    uint32_t count = 4;
    const auto none = [](uint32_t, uint32_t) { return false; };
    assert(retireTimeline(entries, count, 2, none) == 2 && count == 4);
    const auto owner7 = [](uint32_t owner, uint32_t) { return owner == 7; };
    assert(retireTimeline(entries, count, 2, owner7) == 22 && count == 2);
    assert(entries[0].point == 4 && entries[0].seq == 0x80000001u && entries[0].owner == 9);
    assert(entries[1].point == 18 && entries[1].seq == 0xc0000002u && entries[1].owner == 3);
    const auto all = [](uint32_t, uint32_t) { return true; };
    assert(retireTimeline(entries, count, 22, all) == 22 && count == 0);
    assert(retireTimeline(entries, count, 22, none) == 22 && count == 0);
}

struct BatchSyncobj {
    static constexpr uint32_t kPendCap = 4;
    uint32_t npend;
};

void testBatchAttachments() {
    constexpr uint32_t limit = 8;
    struct Ref { uint32_t handle; uint64_t point; };
    BatchSyncobj a {4}, b {3};
    bool aliases = true, advance = false;
    uint32_t lookups, singleChecks, retired, aRetirements;
    uint32_t retirementOrder[limit] {};
    const auto run = [&](const Ref *refs, uint32_t count) {
        lookups = singleChecks = retired = aRetirements = 0;
        const auto find = [&](uint32_t handle) -> BatchSyncobj * {
            ++lookups;
            if (handle == 1) return &a;
            if (handle == 2) return aliases ? &a : &b;
            return handle == 3 ? &b : nullptr;
        };
        const auto retire = [&](BatchSyncobj &obj) {
            assert(retired < limit);
            retirementOrder[retired++] = &obj == &a ? 1u : 3u;
            if (&obj == &a && ++aRetirements == 2 && advance) --obj.npend;
        };
        const auto canAttachOne = [&](BatchSyncobj &obj, uint64_t point) {
            ++singleChecks;
            if (point == 0) return true;
            retire(obj);
            return obj.npend < BatchSyncobj::kPendCap;
        };
        return canAttachBatch<limit>(refs, count, find, canAttachOne, retire);
    };

    assert(run(nullptr, 0) && !lookups && !retired);
    assert(!run(nullptr, limit + 1) && !lookups && !retired);
    const Ref binary[] = {{2, 0}};
    assert(run(binary, 1) && lookups == 1 && singleChecks == 1 && !retired);
    const Ref timeline[] = {{1, 10}};
    assert(!run(timeline, 1) && lookups == 1 && singleChecks == 1 && retired == 1);

    a.npend = 3;
    assert(run(timeline, 1) && lookups == 1 && singleChecks == 1 && retired == 1);
    const Ref duplicate[] = {{1, 10}, {2, 11}, {3, 12}};
    assert(!run(duplicate, 3) && lookups == 2 && retired == 2);
    assert(retirementOrder[0] == 1 && retirementOrder[1] == 1);
    aliases = false;
    assert(run(duplicate, 2) && lookups == 2 && retired == 2);
    assert(retirementOrder[0] == 1 && retirementOrder[1] == 3);
    aliases = true;

    // Three free slots. Equal points on the same handle or an alias each
    // need a slot. Reject the fourth before visiting the final binary output.
    a.npend = 1;
    const Ref repeated[] = {{1, 42}, {1, 42}, {2, 42}, {2, 42}, {3, 0}};
    assert(run(repeated, 3) && retired == 3 && a.npend == 1);
    assert(!run(repeated, 5) && lookups == 4 && retired == 4 && a.npend == 1);

    // The second timeline retirement can observe new fence progress.
    a.npend = 3;
    advance = true;
    const Ref mixed[] = {{1, 10}, {2, 0}, {3, 11}, {2, 12}};
    assert(run(mixed, 4) && lookups == 4 && retired == 3 && a.npend == 2);
    assert(retirementOrder[0] == 1 && retirementOrder[1] == 3 && retirementOrder[2] == 1);

    const Ref invalid[] = {{3, 10}, {4, 0}, {1, 11}};
    assert(!run(invalid, 3) && lookups == 2 && retired == 1 && retirementOrder[0] == 3);
    const Ref maximum[limit] = {{1, 0}, {2, 0}, {3, 0}, {1, 0}, {2, 0}, {3, 0}, {1, 0}, {2, 0}};
    assert(run(maximum, limit) && lookups == limit && !retired && !singleChecks);
}

} // namespace

int main() {
    testRingDecoding();
    testBinaryDecisions();
    testTimelineDecisions();
    testTimelineRetirement();
    testBatchAttachments();
    puts("rn_sync_order_test: PASS");
    return 0;
}
