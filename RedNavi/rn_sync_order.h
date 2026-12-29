// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_RN_SYNC_ORDER_H
#define REDNAVI_RN_SYNC_ORDER_H

// Pure host-testable input syncobj wait policy for RN_UC_SUBMIT.
//
// Each hardware engine (ring 0 compute, ring 1 graphics, ring 2 VCN unified,
// ring 3 SDMA) has a single strict FIFO ring whose submissions terminate with a
// full cache flush + invalidate RELEASE_MEM (or engine completion fence). When an input
// syncobj is already attached to work on the exact same target ring, the GPU
// FIFO enforces ordering without blocking the submitting CPU thread.
// Unsubmitted points must still wait for submission (forSubmit/availOnly), and
// cross-ring dependencies must still wait for completion on the CPU until GPU
// cross-ring WAIT_REG_MEM scheduling exists.

#include <stdint.h>

namespace rn_sync_order {

constexpr uint32_t kRingCompute = 0u;
constexpr uint32_t kRingGfx     = 1u;
constexpr uint32_t kRingVcn     = 2u;
constexpr uint32_t kRingSdma    = 3u;

enum class SubmitWaitAction : uint8_t {
    Done = 0,            // already signaled/completed; no wait needed
    WaitForAttach,       // not yet submitted; wait for submit (availOnly), then re-evaluate
    SameRingOrdered,     // attached to the exact same FIFO ring; hardware FIFO orders it
    WaitForCompletion,   // attached to a different ring; CPU must wait for completion
};

struct PendingEntry {
    uint64_t point;
    uint32_t seq;
    uint32_t owner; // fence owner for retirement. FIFO selection uses the ring tag in seq.
};

// Retain the original order and owner of outstanding points. Polling an
// unchanged timeline must not rewrite the entire pending list.
template <typename Reached>
inline uint64_t retireTimeline(PendingEntry *pend, uint32_t &count, uint64_t value, Reached reached) {
    uint32_t keep = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (reached(pend[i].owner, pend[i].seq)) {
            if (pend[i].point > value) value = pend[i].point;
        } else {
            if (keep != i) pend[keep] = pend[i];
            ++keep;
        }
    }
    count = keep;
    return value;
}

namespace detail {

// Keep the fixed prefix array out of the empty and one-output paths.
template <uint32_t Limit, typename Ref, typename Find, typename Retire>
__attribute__((noinline))
bool checkAttachmentPrefix(const Ref *refs, uint32_t count, Find find, Retire retire) {
    decltype(find(uint32_t{})) resolved[Limit];
    for (uint32_t i = 0; i < count; ++i) {
        auto *object = find(refs[i].handle);
        if (!object) return false;
        resolved[i] = object;
        if (refs[i].point == 0) continue;
        retire(*object);
        // At most i earlier outputs can alias this object. Count them
        // only if the current output might exceed the remaining slots.
        if (object->npend >= object->kPendCap) return false;
        const uint32_t room = object->kPendCap - object->npend;
        if (room > i) continue;
        uint32_t extra = 1;
        for (uint32_t j = 0; j < i; ++j) {
            if (refs[j].point != 0 && resolved[j] == object) ++extra;
        }
        if (extra > room) return false;
    }
    return true;
}

} // namespace detail

// The caller holds the client and any required share lock throughout this
// check. Alias handles count against the same object. Retire at each timeline
// output because the fence can advance during the batch.
template <uint32_t Limit, typename Ref, typename Find, typename CanAttachOne, typename Retire>
inline bool canAttachBatch(const Ref *refs, uint32_t count, Find find, CanAttachOne canAttachOne, Retire retire) {
    static_assert(Limit > 0, "attachment batch must support a single output");
    if (count <= 1) {
        if (count == 0) return true;
        auto *object = find(refs[0].handle);
        return object && canAttachOne(*object, refs[0].point);
    }
    if (count > Limit) return false;
    return detail::checkAttachmentPrefix<Limit>(refs, count, find, retire);
}

inline uint32_t seqRing(uint32_t seq) {
    const uint32_t tag = seq >> 30u;
    if (tag == 0u) return kRingCompute;
    if (tag == 1u) return kRingSdma;
    return tag == 2u ? kRingGfx : kRingVcn;
}

inline SubmitWaitAction decideBinaryWait(bool done, uint32_t binSeq, uint32_t targetRing) {
    if (done) return SubmitWaitAction::Done;
    if (binSeq == 0u) return SubmitWaitAction::WaitForAttach;
    return seqRing(binSeq) == targetRing ? SubmitWaitAction::SameRingOrdered
                                         : SubmitWaitAction::WaitForCompletion;
}

inline SubmitWaitAction decideTimelineWait(bool done, uint64_t waitPoint,
                                           const PendingEntry *pend, uint32_t npend,
                                           uint32_t targetRing) {
    if (done) return SubmitWaitAction::Done;
    if (!pend || npend == 0u) return SubmitWaitAction::WaitForAttach;
    // A timeline wait on `waitPoint` is satisfied by the earliest attached
    // point >= waitPoint. Only skip the CPU wait if that triggering entry is
    // strictly on the same FIFO ring.
    bool found = false;
    uint64_t bestPoint = 0u;
    uint32_t bestSeq = 0u;
    for (uint32_t i = 0u; i < npend; i++) {
        if (pend[i].seq == 0u || pend[i].point < waitPoint) continue;
        if (!found || pend[i].point < bestPoint) {
            found = true;
            bestPoint = pend[i].point;
            bestSeq = pend[i].seq;
            if (bestPoint == waitPoint) break; // First exact match wins ties.
        }
    }
    if (!found) return SubmitWaitAction::WaitForAttach;
    return seqRing(bestSeq) == targetRing ? SubmitWaitAction::SameRingOrdered
                                          : SubmitWaitAction::WaitForCompletion;
}

} // namespace rn_sync_order

#endif
