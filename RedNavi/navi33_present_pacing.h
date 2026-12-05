// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_PRESENT_PACING_H
#define REDNAVI_NAVI33_PRESENT_PACING_H

// What the display showed, vertical blank by vertical blank: the pure part. The scanout
// statistics count the intervals between flip submissions, which says when WindowServer asked
// for a frame, not whether the frame made its refresh: two submissions 13 ms apart on a 100 Hz
// display may or may not have skipped one. This record is fed once per vertical blank interrupt
// with the number of flips written so far and counts the refreshes that showed a new frame and
// the ones that repeated the frame before, so the 1% low of an animation can be read from the
// glass side. No kernel includes; the probe kext and the host test share it.

#include <stdint.h>

namespace rn_navi33 {
namespace present_pacing {

// A frame repeated for more refreshes than this was not a late frame of an animation: nothing
// was being drawn (50 ms at 100 Hz, the same bound the submit-interval histogram uses).
constexpr uint32_t kMaxAnimationHold = 5u;
// Vertical blanks one interrupt may report at once (entries drained late in one batch).
constexpr uint32_t kMaxBatch = 64u;

struct State {
    uint64_t vblanks = 0u;        // vertical blanks seen
    uint64_t newFrames = 0u;      // of those, the ones that showed a frame newer than the one before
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

/** The 1% low in frames per second of the frames shown between two snapshots, at refreshHz. */
inline double onePercentLowFps(const State &before, const State &after, double refreshHz) {
    const uint64_t frames = after.newFrames - before.newFrames;
    if (frames == 0u || refreshHz <= 0.0) return 0.0;
    const uint64_t need = frames / 100u ? frames / 100u : 1u;
    const uint64_t r3 = after.repeat3Plus - before.repeat3Plus;
    const uint64_t r2 = after.repeat2 - before.repeat2;
    const uint64_t r1 = after.repeat1 - before.repeat1;
    if (r3 >= need) return refreshHz / 4.0;
    if (r3 + r2 >= need) return refreshHz / 3.0;
    if (r3 + r2 + r1 >= need) return refreshHz / 2.0;
    return refreshHz;
}

} // namespace present_pacing
} // namespace rn_navi33

#endif
