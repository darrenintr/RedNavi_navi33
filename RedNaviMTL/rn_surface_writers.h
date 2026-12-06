// SPDX-License-Identifier: BSD-3-Clause
// Included after RedNaviMTLTexture. The frame/segment write set owns the roots.
#pragma once

// Keep the common case on the stack. Foundation key creation and insertion
// cost more than a short pointer scan (rn_surface_writers_test --bench).
enum { RN_INLINE_SURFACE_WRITERS = 48 };
typedef struct {
    unsigned count;
    RedNaviMTLTexture *__unsafe_unretained roots[RN_INLINE_SURFACE_WRITERS];
    NSMutableDictionary *byPlane;
} RNSurfaceWriters;

static inline id<NSCopying> rn_surface_writer_key(RedNaviMTLTexture *t) {
    if (t->surfPlane > UINT32_MAX) return @[@(t->surfId), @(t->surfPlane)];
    return @(((uint64_t)t->surfPlane << 32) | t->surfId);
}

// NSNull means two distinct writers in one record: even a lookup of either
// writer itself aliases the other one. Reads alone never populate the index.
static inline BOOL rn_surface_writer_access(RNSurfaceWriters *writers, RedNaviMTLTexture *t, BOOL add) {
    if (!writers->byPlane) {
        BOOL conflict = NO;
        for (unsigned i = 0; i < writers->count; i++) {
            RedNaviMTLTexture *__unsafe_unretained w = writers->roots[i];
            if (w->surfId != t->surfId || w->surfPlane != t->surfPlane) continue;
            if (w == t) return NO;
            if (!add) return YES;
            // Promote even a small group so subsequent queries see both writers.
            conflict = YES;
            break;
        }
        if (!add) return NO;
        if (!conflict && writers->count < RN_INLINE_SURFACE_WRITERS) {
            writers->roots[writers->count++] = t;
            return NO;
        }
        writers->byPlane = [NSMutableDictionary dictionaryWithCapacity:writers->count + 1];
        for (unsigned i = 0; i < writers->count; i++) {
            RedNaviMTLTexture *w = writers->roots[i];
            writers->byPlane[rn_surface_writer_key(w)] = w;
        }
    }
    id<NSCopying> key = rn_surface_writer_key(t);
    id prev = writers->byPlane[key];
    if (add && !prev) writers->byPlane[key] = t;
    else if (add && prev != t && prev != [NSNull null]) writers->byPlane[key] = [NSNull null];
    return prev && prev != t;
}
