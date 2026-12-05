// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef RN_FRAME_STATS_H
#define RN_FRAME_STATS_H

#include <math.h>
#include <stddef.h>
#include <stdlib.h>

static inline int compareDouble(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// Nearest rank, for the bounded sample arrays in rn_anim_pacing.
static inline double percentile(const double *sorted, size_t count, unsigned p) {
    return count && p && p <= 100 ? sorted[(count * p - 1) / 100] : 0;
}

static inline double rn_one_percent_low(const double *sortedMs, size_t count) {
    if (count < 100) return 0;
    const size_t tail = (count + 99) / 100;
    double sum = 0;
    for (size_t i = count - tail; i < count; i++) sum += sortedMs[i];
    return sum > 0 && isfinite(sum) ? 1000.0 * tail / sum : 0;
}

// The callbacks can run out of order. Never silently discard a missing stamp,
// a dropped drawable (presentedTime == 0), or two drawables on one refresh.
static inline size_t rn_presentation_intervals(double *times, size_t count) {
    if (count < 2) return 0;
    for (size_t i = 0; i < count; i++)
        if (!isfinite(times[i]) || times[i] <= 0) return 0;
    qsort(times, count, sizeof(*times), compareDouble);
    for (size_t i = 1; i < count; i++) {
        const double ms = (times[i] - times[i - 1]) * 1000.0;
        if (!(ms > 0) || !isfinite(ms)) return 0;
        times[i - 1] = ms;
    }
    qsort(times, count - 1, sizeof(*times), compareDouble);
    return count - 1;
}

#endif
