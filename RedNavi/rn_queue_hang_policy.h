#ifndef REDNAVI_RN_QUEUE_HANG_POLICY_H
#define REDNAVI_RN_QUEUE_HANG_POLICY_H
// SPDX-License-Identifier: BSD-3-Clause
//
// What to do with a queue that stopped making progress.
//
// The reset the driver has (RedNaviProbe::resetQueue) drives the Navi 32
// SDMA queue. On Navi 33 the compute queue belongs to the MES and that reset
// does not exist on the card: running it there would touch registers the
// firmware owns. The Navi 33 queue has a reset of its own: the scheduler
// takes the queue away (REMOVE_QUEUE) and maps it again (ADD_QUEUE), which
// is what rn_navi33_mes_reset() does.
//
// Pure policy: no MMIO, no locks, no allocation, no knowledge of the driver
// types. The kernel only applies what this file decides, and the tests here
// decide it without a card.
#include <stdint.h>

namespace rn_queue_hang {

enum class Card : uint8_t {
    Navi32,      // the compute ring is an SDMA queue: a reset exists
    Navi33,      // the compute ring belongs to the MES: no reset
};

enum class Action : uint8_t {
    ResetSdmaQueue,       // the Navi 32 reset: the driver resets the compute ring's SDMA queue
    ResetMesQueue,        // the Navi 33 reset: the scheduler takes the queue away and maps it again
    ReportLostOnly,       // no reset could be done: report the work as lost, leave the queue alone
};

struct Input {
    Card card = Card::Navi32;
};

struct Decision {
    Action action = Action::ResetSdmaQueue;
    bool mayResetHardware = true;     // this card has a reset for this queue
    // The work that was queued did not run and the caller has to say so. The
    // Navi 32 reset settles the fences of every connection itself; the Navi 33
    // reset does not touch them, so the caller marks the lost numbers.
    bool mustReportLost = false;
};

inline Decision inspect(const Input &i) {
    Decision d{};
    if (i.card == Card::Navi33) {
        d.action = Action::ResetMesQueue;
        d.mayResetHardware = true;
        d.mustReportLost = true;
    }
    return d;
}

// The sequence numbers that did not run. The queue was stuck at the fence it
// had, so everything above that fence and up to the last number the
// connection submitted is lost. The graphics queue's numbers carry bit 31.
struct LostRange {
    uint32_t from = 1;     // the first number that did not run
    uint32_t to = 0;       // the last one; from > to means that none was lost
    uint32_t fence = 0;    // the fence to write: every number up to it counts as done
};

inline LostRange lostRange(uint32_t fenceValue, uint32_t lastSubmitted, bool graphics) {
    constexpr uint32_t kSeqMask = 0x7fffffffu;
    constexpr uint32_t kGfxBit = 0x80000000u;
    const uint32_t base = graphics ? kGfxBit : 0u;
    const uint32_t fence = fenceValue & kSeqMask;
    const uint32_t last = lastSubmitted & kSeqMask;
    LostRange r{};
    r.from = ((fence + 1u) & kSeqMask) | base;
    r.to = last | base;
    r.fence = last | base;
    return r;
}

// How many numbers the range holds, modulo 2^31. An empty range (from > to)
// holds none.
inline uint32_t countLost(const LostRange &r) {
    return (r.to - r.from + 1u) & 0x7fffffffu;
}

}  // namespace rn_queue_hang
#endif
