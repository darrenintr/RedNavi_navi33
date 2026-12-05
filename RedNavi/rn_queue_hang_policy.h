#ifndef REDNAVI_RN_QUEUE_HANG_POLICY_H
#define REDNAVI_RN_QUEUE_HANG_POLICY_H
// SPDX-License-Identifier: BSD-3-Clause
//
// What to do with a queue that stopped making progress.
//
// Navi 32 keeps its existing watchdog reset. On Navi 33 a stalled fence does
// not prove the engine has stopped fetching or writing memory. The watchdog
// reports a timeout. A separate administrator diagnostic can remap a drained
// MES compute queue.
//
// Pure policy: no MMIO, no locks, no allocation, no knowledge of the driver
// types. The kernel only applies what this file decides, and the tests here
// decide it without a card.
#include <stdint.h>

namespace rn_queue_hang {

enum class Card : uint8_t {
    Navi32,
    Navi33,
};

enum class Action : uint8_t {
    ResetLegacyQueue,
    ReportTimeout,
};

struct Input {
    Card card = Card::Navi32;
    bool optInNavi33Reset = false;
};

inline Action inspect(const Input &i) {
    if (i.card == Card::Navi33)
        return i.optInNavi33Reset ? Action::ResetLegacyQueue : Action::ReportTimeout;
    return Action::ResetLegacyQueue;
}

}  // namespace rn_queue_hang
#endif
