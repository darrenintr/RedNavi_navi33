// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_PRESENT_PACING_H
#define REDNAVI_NAVI33_PRESENT_PACING_H

// Flip requests sampled at VBlank IRQ drain time. A register write is not latch
// confirmation; a batch of IRQs cannot identify which refresh got a new surface.
// These counters describe submission cadence, not displayed frame intervals.

#include <stdint.h>

namespace rn_navi33 {
namespace present_pacing {

// Longer gaps use a separate bucket; a stall and an idle desktop are indistinguishable.
constexpr uint32_t kMaxAnimationHold = 5u;
// Vertical blanks one interrupt may report at once (entries drained late in one batch).
constexpr uint32_t kMaxBatch = 64u;

struct State {
    uint64_t vblanks = 0u;        // vertical blanks seen
    uint64_t newFrames = 0u;      // samples in which the request generation changed
    uint32_t repeat1 = 0u;        // frames that stayed for two refreshes during an animation
    uint32_t repeat2 = 0u;        // three refreshes
    uint32_t repeat3Plus = 0u;    // four to kMaxAnimationHold + 1 refreshes
    uint32_t idleGaps = 0u;       // longer than that: the screen was not animating
    uint32_t maxRepeat = 0u;      // the longest repeat counted as part of an animation
    uint32_t hold = 0u;           // refreshes the frame on screen has been repeated so far
    uint32_t lastFlipGeneration = 0u;
    bool primed = false;
};

/** Account `count` vertical blanks; flipGeneration counts the flips written to the display so far. */
inline void onVblanks(State &s, uint32_t flipGeneration, uint32_t count) {
    if (count > kMaxBatch) count = kMaxBatch;
    for (uint32_t i = 0u; i < count; ++i) {
        s.vblanks++;
        if (!s.primed) {
            s.primed = true;
            s.lastFlipGeneration = flipGeneration;
            continue;
        }
        // A batch reports several refreshes at once; the flips written since the last report can
        // only be attributed to the first of them.
        const bool fresh = i == 0u && flipGeneration != s.lastFlipGeneration;
        if (!fresh) {
            if (s.hold != UINT32_MAX) s.hold++;
            continue;
        }
        s.lastFlipGeneration = flipGeneration;
        s.newFrames++;
        if (s.hold > kMaxAnimationHold) {
            s.idleGaps++;
        } else if (s.hold != 0u) {
            if (s.hold == 1u) s.repeat1++;
            else if (s.hold == 2u) s.repeat2++;
            else s.repeat3Plus++;
            if (s.hold > s.maxRepeat) s.maxRepeat = s.hold;
        }
        s.hold = 0u;
    }
}

} // namespace present_pacing
} // namespace rn_navi33

#endif
