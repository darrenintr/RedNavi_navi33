// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdlib.h>

// surfAll is immutable during import and contains distinct roots, including t.
// Host DMA aliases by IOSurface ID, NOT by plane: locking covers the whole surface.
typedef struct {
    NSUInteger roots, duplicates;
    unsigned scans;
    NSMutableData *storage;
    uint32_t *ids;
    uint32_t local[64];
} RNSurfaceImportAliases;

static inline int rn_compare_surface_ids(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static inline BOOL rn_import_has_alias(RNSurfaceImportAliases *index, NSOrderedSet *surfAll, RedNaviMTLTexture *t) {
    if (!index->ids) {
        if (!index->roots) index->roots = surfAll.count;
        NSUInteger n = index->roots;
        if (n < 2) return NO;
        if (n < 8 || index->scans++ < 4) {
            for (RedNaviMTLTexture *other in surfAll)
                if (other != t && other->surf && other->surfId == t->surfId) return YES;
            return NO;
        }
        if (n <= sizeof(index->local) / sizeof(*index->local)) index->ids = index->local;
        else {
            index->storage = [NSMutableData dataWithLength:n * sizeof(uint32_t)];
            index->ids = index->storage.mutableBytes;
            if (!index->ids) return YES;  // Leave the texture on its non-DMA fallback.
        }
        NSUInteger used = 0;
        for (RedNaviMTLTexture *other in surfAll)
            if (other->surf) index->ids[used++] = other->surfId;
        qsort(index->ids, used, sizeof(uint32_t), rn_compare_surface_ids);
        // Keep just the repeated IDs: when all surfaces are distinct every
        // subsequent lookup is a single zero check.
        for (NSUInteger i = 1; i < used; i++) {
            uint32_t id_ = index->ids[i];
            if (id_ == index->ids[i - 1] &&
                (!index->duplicates || index->ids[index->duplicates - 1] != id_))
                index->ids[index->duplicates++] = id_;
        }
    }
    return index->duplicates && bsearch(&t->surfId, index->ids, index->duplicates,
                                        sizeof(uint32_t), rn_compare_surface_ids) != NULL;
}
