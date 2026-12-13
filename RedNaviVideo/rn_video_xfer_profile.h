// SPDX-License-Identifier: BSD-3-Clause
// Session-local CPU timings. No allocation, logging or extra locks on the sample path.
#ifndef RN_VIDEO_XFER_PROFILE_H
#define RN_VIDEO_XFER_PROFILE_H

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>

enum rn_video_stage {
    RN_VIDEO_RESERVE_LOCK, RN_VIDEO_XFER_LOCK, RN_VIDEO_DECODE_WAIT,
    RN_VIDEO_QUEUE_SUBMIT, RN_VIDEO_FENCE_WAIT, RN_VIDEO_CPU_COPY,
    RN_VIDEO_FFMPEG_XFER, RN_VIDEO_PUBLISH, RN_VIDEO_STAGE_COUNT
};

#define RN_VIDEO_XFER_SAMPLES 256u

typedef struct {
    // Publish/reserve may run outside xfer_lock. Only read the ring after drain.
    _Atomic uint64_t count, errors;
    _Atomic uint64_t ns[RN_VIDEO_XFER_SAMPLES];
} rn_video_metric_t;

typedef struct {
    rn_video_metric_t stage[RN_VIDEO_STAGE_COUNT];
} rn_video_xfer_profile_t;

static inline rn_video_xfer_profile_t *rn_video_xfer_profile_create(const char *opt) {
    if (!opt || opt[0] != '1' || opt[1] != '\0') return NULL;
    rn_video_xfer_profile_t *profile = malloc(sizeof(*profile));
    if (!profile) return NULL;  // Diagnostics must never block session creation.
    for (size_t k = 0; k < RN_VIDEO_STAGE_COUNT; k++) {
        rn_video_metric_t *m = &profile->stage[k];
        atomic_init(&m->count, 0);
        atomic_init(&m->errors, 0);
        for (size_t j = 0; j < RN_VIDEO_XFER_SAMPLES; j++) atomic_init(&m->ns[j], 0);
    }
    return profile;
}

static inline void rn_video_metric_record(rn_video_metric_t *m, uint64_t ns, int failed) {
    uint64_t i = atomic_fetch_add_explicit(&m->count, 1, memory_order_relaxed);
    atomic_store_explicit(&m->ns[i % RN_VIDEO_XFER_SAMPLES], ns, memory_order_relaxed);
    if (failed) atomic_fetch_add_explicit(&m->errors, 1, memory_order_relaxed);
}

static inline int rn_video_time_compare(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

typedef struct {
    uint64_t count, errors, p50, p95, p99;
    unsigned samples;
} rn_video_metric_summary_t;

// Called only after all producers have drained. Counts span the session;
// nearest-rank percentiles cover the most recent bounded sample window.
static inline rn_video_metric_summary_t rn_video_metric_summary(const rn_video_metric_t *m) {
    rn_video_metric_summary_t r = {0};
    r.count = atomic_load_explicit(&m->count, memory_order_relaxed);
    r.errors = atomic_load_explicit(&m->errors, memory_order_relaxed);
    unsigned n = r.count < RN_VIDEO_XFER_SAMPLES ? (unsigned)r.count : RN_VIDEO_XFER_SAMPLES;
    if (!n) return r;
    uint64_t a[RN_VIDEO_XFER_SAMPLES];
    for (unsigned i = 0; i < n; i++) a[i] = atomic_load_explicit(&m->ns[i], memory_order_relaxed);
    qsort(a, n, sizeof(a[0]), rn_video_time_compare);
    r.samples = n;
    r.p50 = a[(n * 50u - 1u) / 100u];
    r.p95 = a[(n * 95u - 1u) / 100u];
    r.p99 = a[(n * 99u - 1u) / 100u];
    return r;
}

#endif
