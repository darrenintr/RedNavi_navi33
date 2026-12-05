// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "rn_frame_stats.h"
#include <assert.h>

int main(void) {
    // Callbacks may arrive out of order; retain the full 125 ms hitch.
    double stamps[] = {1.25, 1.0625, 1.1875, 1.0, 1.375};
    assert(rn_presentation_intervals(stamps, 5) == 4);
    assert(stamps[0] == 62.5 && stamps[3] == 125.0);

    double samples[200];
    for (size_t i = 0; i < 198; i++) samples[i] = 5;
    samples[198] = 12;
    samples[199] = 28;
    // Reciprocal p99 would incorrectly pass a 120 FPS target here.
    assert(percentile(samples, 200, 99) == 5);
    assert(rn_one_percent_low(samples, 200) == 50);
    assert(rn_one_percent_low(samples, 99) == 0);

    const double bad[] = {0, -1, 3, NAN, INFINITY};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        double incomplete[] = {3, 4, bad[i]};
        assert(rn_presentation_intervals(incomplete, 3) == 0);
    }
    return 0;
}
