// The decision of the import path: is the surface compared against its host
// copy, or is the comparison skipped because the seed of the surface did not
// move since the last sync?
//
// The comparison of every surface of every frame is the largest cost of the
// plug-in: 104.4 GB were compared in 65 seconds, against 6.4 GB of copy. The
// win is in not comparing, and the seed is what says whether the content of a
// surface moved: a writer advances it when it writes. It is not trusted by
// default, because a writer was seen changing the pixels without advancing
// it; the audit in the import path counts that case, and the fast path is
// only used when the trial asks for it.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The fast path is off unless the trial asks for it (RN_MTL_SURFACE_SEED=1).
static inline int rn_surface_seed_fast_path_enabled(void) {
    const char *value = getenv("RN_MTL_SURFACE_SEED");
    return value && strcmp(value, "1") == 0;
}

// The seed of the surface is the seed of the last sync: when it did not move,
// the host copy is the content of the surface and the image holds it already.
// The baseline is only good when the last sync succeeded: a failed sync
// leaves a seed that says nothing about the content.
static inline int rn_surface_seed_unchanged(int seedValid, uint32_t seed, uint32_t lastSeed) {
    return seedValid && seed == lastSeed;
}