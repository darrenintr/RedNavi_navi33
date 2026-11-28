// The decision of the import path: is the surface compared against its host
// copy, or is the comparison skipped because the seed of the surface did not
// move since the last sync?
//
// The comparison of every surface of every frame is the largest cost of the
// plug-in: 104.4 GB were compared in 65 seconds, against 6.4 GB of copy. The
// win is in not comparing, and the seed is what says whether the content of a
// surface moved: a writer advances it when it writes.
//
// The fast path is on. It was off while the audit counted the cases where the
// content of a surface moved without the seed; the audit keeps running on a
// sample of the surfaces (one comparison in RN_SEED_SAMPLE), so a writer that
// breaks the rule is still caught. A caught surface is compared again from
// then on, and the seed is not trusted any more at all: the audit looks at one
// surface in RN_SEED_SAMPLE, so another surface may be in the same case and
// would keep a stale frame on the screen. A stale frame is worse than a slow
// one.
#pragma once
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The fast path skips the comparison of the surfaces whose seed did not move.
// RN_MTL_SURFACE_SEED=0 asks for the comparison of every surface, which is the
// audit run of the seed.
static inline int rn_surface_seed_fast_path_enabled(void) {
    const char *value = getenv("RN_MTL_SURFACE_SEED");
    return !(value && strcmp(value, "0") == 0);
}

// WindowServer's menu bar strips can change pixels at the same IOSurface seed.
// They are cheap to compare on each read, including at doubled resolution.
static inline int rn_surface_requires_pixel_check(uint32_t width, uint32_t height) {
    return width >= 256 && height != 0 && height <= 48;
}

// The seed of the surface is the seed of the last sync: when it did not move,
// the host copy is the content of the surface and the image holds it already.
// The baseline is only good when the last sync succeeded: a failed sync
// leaves a seed that says nothing about the content.
static inline int rn_surface_seed_unchanged(int seedValid, uint32_t seed, uint32_t lastSeed) {
    return seedValid && seed == lastSeed;
}

static inline int rn_surface_seed_wrapper_unchanged(int wrapperSeedValid, uint32_t wrapperSeed,
                                                    int cacheSeedValid, uint32_t cacheSeed, uint32_t seed) {
    return wrapperSeedValid && wrapperSeed == seed && rn_surface_seed_unchanged(cacheSeedValid, seed, cacheSeed);
}

// Advance the clean count on a successful Host-DMA import of an already-observed wrapper
// so unchanged static IOSurfaces can reach RN_SEED_WARMUP and enter the fast seed skip path.
// Shared-VRAM imports, untrusted surfaces, and fresh wrappers (wrapperSeedValid == 0) leave
// clean unchanged so a recycled IOSurfaceID still performs at least one full import.
static inline unsigned rn_surface_seed_dma_next_clean(int isSharedVram, int untrusted,
                                                      int wrapperSeedValid, int cacheSeedValid,
                                                      unsigned clean) {
    if (!isSharedVram && !untrusted && wrapperSeedValid && cacheSeedValid && clean < UINT32_MAX)
        return clean + 1u;
    return clean;
}

// The audit of the seed of the surfaces.
//
// The counters are drained when the log line is written and not before. The
// commit of a command buffer runs sixty times a second and the line is
// written every five seconds: draining on every commit threw away the
// counts of the seconds in between, and the line showed the slice since the
// last commit (a few comparisons instead of the thousand of the window).
typedef struct {
    long compared;         // the syncs that compared the surface against its host copy
    long seed_moved;       // of those, the ones whose seed moved
    long changed_wo_seed;  // of those, the ones whose content changed and whose seed did not move
} rn_seed_audit;

static _Atomic long rn_seed_audit_compared __attribute__((unused));
static _Atomic long rn_seed_audit_moved __attribute__((unused));
static _Atomic long rn_seed_audit_changed __attribute__((unused));

// One comparison of a surface against its host copy: the seed says whether
// the content moved, the copy says what changed.
static inline void rn_seed_audit_count(int seed_moved, int content_changed) {
    atomic_fetch_add(&rn_seed_audit_compared, 1);
    if (seed_moved) atomic_fetch_add(&rn_seed_audit_moved, 1);
    else if (content_changed) atomic_fetch_add(&rn_seed_audit_changed, 1);
}

// The counts of the window; the counters are empty again afterwards.
static inline void rn_seed_audit_take(rn_seed_audit *out) {
    out->compared = atomic_exchange(&rn_seed_audit_compared, 0);
    out->seed_moved = atomic_exchange(&rn_seed_audit_moved, 0);
    out->changed_wo_seed = atomic_exchange(&rn_seed_audit_changed, 0);
}
