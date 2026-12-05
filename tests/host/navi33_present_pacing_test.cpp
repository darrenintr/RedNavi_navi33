// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "navi33_present_pacing.h"

#include <cassert>
#include <cstdio>

using namespace rn_navi33::present_pacing;

int main() {
    // A frame on every refresh: nothing repeats.
    State smooth;
    uint32_t generation = 7u;
    onVblanks(smooth, generation, 1u);                   // the first refresh only primes the record
    assert(smooth.vblanks == 1u && smooth.newFrames == 0u && smooth.primed);
    for (int i = 0; i < 1000; i++) onVblanks(smooth, ++generation, 1u);
    assert(smooth.vblanks == 1001u && smooth.newFrames == 1000u);
    assert(smooth.repeat1 == 0u && smooth.repeat2 == 0u && smooth.repeat3Plus == 0u && smooth.idleGaps == 0u && smooth.maxRepeat == 0u);

    // Two flips inside one refresh interval are one frame on the glass.
    State doubled = smooth;
    generation += 2u;
    onVblanks(doubled, generation, 1u);
    assert(doubled.newFrames == smooth.newFrames + 1u && doubled.repeat1 == 0u);

    // Every tenth frame misses its refresh: 10 % of the frames stay for two refreshes.
    State dropping;
    generation = 0u;
    onVblanks(dropping, generation, 1u);
    for (int i = 0; i < 500; i++) {
        if (i % 10 == 9) onVblanks(dropping, generation, 1u);       // nothing new this refresh
        onVblanks(dropping, ++generation, 1u);
    }
    assert(dropping.newFrames == 500u && dropping.repeat1 == 50u && dropping.repeat2 == 0u && dropping.maxRepeat == 1u);
    assert(dropping.vblanks == 551u);

    // Infrequent gaps still increment the repeat counter.
    State rare;
    generation = 0u;
    onVblanks(rare, generation, 1u);
    for (int i = 0; i < 1000; i++) {
        if (i == 400 || i == 800) onVblanks(rare, generation, 1u);
        onVblanks(rare, ++generation, 1u);
    }
    assert(rare.newFrames == 1000u && rare.repeat1 == 2u);

    // Longer holds: three and four refreshes are hitches, a second of nothing is an idle screen.
    State holds;
    generation = 0u;
    onVblanks(holds, generation, 1u);
    onVblanks(holds, ++generation, 1u);
    onVblanks(holds, generation, 2u);                    // two refreshes without a flip, reported as one batch
    onVblanks(holds, ++generation, 1u);
    assert(holds.repeat2 == 1u && holds.maxRepeat == 2u);
    onVblanks(holds, generation, 1u);
    onVblanks(holds, generation, 1u);
    onVblanks(holds, generation, 1u);
    onVblanks(holds, ++generation, 1u);
    assert(holds.repeat3Plus == 1u && holds.maxRepeat == 3u);
    for (int i = 0; i < 100; i++) onVblanks(holds, generation, 1u);
    onVblanks(holds, ++generation, 1u);
    assert(holds.idleGaps == 1u && holds.repeat3Plus == 1u && holds.maxRepeat == 3u);
    assert(holds.hold == 0u && holds.newFrames == 4u);
    // The bound itself is still a hitch; one more refresh is idle.
    State bound;
    onVblanks(bound, 0u, 1u);
    onVblanks(bound, 0u, kMaxAnimationHold);
    onVblanks(bound, 1u, 1u);
    assert(bound.repeat3Plus == 1u && bound.idleGaps == 0u && bound.maxRepeat == kMaxAnimationHold);
    onVblanks(bound, 1u, kMaxAnimationHold + 1u);
    onVblanks(bound, 2u, 1u);
    assert(bound.repeat3Plus == 1u && bound.idleGaps == 1u);

    // A batch that carries a flip shows it on its first refresh and repeats it on the rest.
    State batch;
    onVblanks(batch, 0u, 1u);
    onVblanks(batch, 1u, 3u);
    assert(batch.vblanks == 4u && batch.newFrames == 1u && batch.hold == 2u);
    onVblanks(batch, 2u, 1u);
    assert(batch.repeat2 == 1u);
    // An oversized batch is bounded.
    State huge;
    onVblanks(huge, 0u, 1u);
    onVblanks(huge, 0u, 100000u);
    assert(huge.vblanks == 1u + kMaxBatch);

    // The generation counter may wrap.
    State wrap;
    onVblanks(wrap, 0xffffffffu, 1u);
    onVblanks(wrap, 0u, 1u);
    assert(wrap.newFrames == 1u);

    std::puts("navi33_present_pacing_test: PASS");
    return 0;
}
