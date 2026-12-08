// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Pure host-testable helpers for Layer 1 multi-planar IOSurface host-import
// sharing (deduplicating per-surface USERPTR BOs across Y/UV planes) and
// bounce-buffer sub-allocation batching.

#ifndef REDNAVI_RN_HOST_IMPORT_SHARE_H
#define REDNAVI_RN_HOST_IMPORT_SHARE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RN_HOST_IMPORT_TABLE_CAP 512u
#define RN_BOUNCE_OFFSET_ALIGN   256u

// Choose the host-import span size for an IOSurface plane.
// For multi-planar surfaces (NV12/P010), importing the full page-aligned
// IOSurface allocation lets Plane 0 (Y) and Plane 1 (UV) share a single
// pinned USERPTR buffer (cutting kernel page wiring, GPU VA_MAP, MES TLB
// invalidation, and host-import cache bytes in half).
static inline size_t rn_host_import_choose_bytes(int is_planar,
                                                 size_t plane_bytes,
                                                 size_t mapped_allocation,
                                                 size_t max_import_bytes) {
    if (!plane_bytes || plane_bytes > mapped_allocation || plane_bytes > max_import_bytes)
        return 0;
    if (is_planar && mapped_allocation <= max_import_bytes)
        return mapped_allocation;
    return plane_bytes;
}

typedef struct {
    uint32_t surf_id;
    uintptr_t address;
    size_t bytes;
    void *handle;
    uint32_t refs;
    uint32_t cached_refs;
} rn_host_import_slot;

typedef struct {
    rn_host_import_slot slots[RN_HOST_IMPORT_TABLE_CAP];
    uint32_t active;
} rn_host_import_table;

static inline void rn_host_import_table_init(rn_host_import_table *t) {
    if (t) memset(t, 0, sizeof(*t));
}

// Acquire an existing shared read-only host-import handle covering
// [address, address + bytes) for the same IOSurface ID.
// Returns the handle with incremented refcount, or NULL on miss.
static inline void *rn_host_import_table_acquire(rn_host_import_table *t,
                                                 uint32_t surf_id,
                                                 uintptr_t address,
                                                 size_t bytes) {
    if (!t || !surf_id || !address || !bytes) return NULL;
    for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
        rn_host_import_slot *s = &t->slots[i];
        if (s->refs > 0u && s->surf_id == surf_id &&
            s->address == address && s->bytes >= bytes) {
            if (s->refs == UINT32_MAX) return NULL;
            s->refs++;
            return s->handle;
        }
    }
    return NULL;
}

// Insert a newly created read-only host-import handle into the sharing table.
// Return values:
//   1: inserted with refs = 1 (caller keeps `handle` as tracked shared entry)
//   0: concurrent winner already existed covering [address, address + bytes);
//      winner's refs incremented and returned in `*out_existing` (caller must
//      destroy its redundant `handle`)
//  -1: table full or invalid args (caller keeps `handle` unshared)
static inline int rn_host_import_table_insert(rn_host_import_table *t,
                                              uint32_t surf_id,
                                              uintptr_t address,
                                              size_t bytes,
                                              void *handle,
                                              void **out_existing) {
    if (out_existing) *out_existing = NULL;
    if (!t || !surf_id || !address || !bytes || !handle) return -1;
    int free_slot = -1;
    for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
        rn_host_import_slot *s = &t->slots[i];
        if (s->refs > 0u) {
            if (s->surf_id == surf_id && s->address == address && s->bytes >= bytes) {
                if (s->refs == UINT32_MAX) return -1;
                s->refs++;
                if (out_existing) *out_existing = s->handle;
                return 0;
            }
        } else if (free_slot < 0) {
            free_slot = (int)i;
        }
    }
    if (free_slot < 0) return -1;
    rn_host_import_slot *dst = &t->slots[free_slot];
    dst->surf_id = surf_id;
    dst->address = address;
    dst->bytes = bytes;
    dst->handle = handle;
    dst->refs = 1u;
    dst->cached_refs = 0u;
    t->active++;
    return 1;
}

// Release one reference to `handle`.
// Returns 1 if the caller should destroy `handle` (either untracked or last ref),
// or 0 if another image still holds a reference.
static inline int rn_host_import_table_release(rn_host_import_table *t,
                                               void *handle,
                                               int *out_was_tracked) {
    if (out_was_tracked) *out_was_tracked = 0;
    if (!handle) return 0;
    if (!t) return 1;
    for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
        rn_host_import_slot *s = &t->slots[i];
        if (s->refs > 0u && s->handle == handle) {
            if (out_was_tracked) *out_was_tracked = 1;
            s->refs--;
            if (s->refs == 0u) {
                memset(s, 0, sizeof(*s));
                if (t->active > 0u) t->active--;
                return 1;
            }
            return 0;
        }
    }
    return 1;
}

// Account for a cached image holding `handle` entering imageCache[].
// Returns the byte delta to add to imageCacheHostImportBytes so a buffer
// shared by multiple cached planes is charged exactly once.
static inline size_t rn_host_import_table_cache_enter(rn_host_import_table *t,
                                                      void *handle,
                                                      size_t fallback_bytes) {
    if (!handle) return 0;
    if (t) {
        for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
            rn_host_import_slot *s = &t->slots[i];
            if (s->refs > 0u && s->handle == handle) {
                s->cached_refs++;
                return s->cached_refs == 1u ? s->bytes : 0u;
            }
        }
    }
    return fallback_bytes;
}

// Account for a cached image holding `handle` leaving imageCache[] (evict,
// hit, recycle, or host-binding detach).
// Returns the byte delta to subtract from imageCacheHostImportBytes.
static inline size_t rn_host_import_table_cache_leave(rn_host_import_table *t,
                                                      void *handle,
                                                      size_t fallback_bytes) {
    if (!handle) return 0;
    if (t) {
        for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
            rn_host_import_slot *s = &t->slots[i];
            if (s->refs > 0u && s->handle == handle) {
                if (s->cached_refs > 0u) {
                    s->cached_refs--;
                    return s->cached_refs == 0u ? s->bytes : 0u;
                }
                return 0u;
            }
        }
    }
    return fallback_bytes;
}

static inline void rn_host_import_table_cache_clear(rn_host_import_table *t) {
    if (!t) return;
    for (uint32_t i = 0; i < RN_HOST_IMPORT_TABLE_CAP; i++) {
        t->slots[i].cached_refs = 0u;
    }
}

// Sub-allocate a chunk inside the fixed VRAM bounce buffer so multiple large
// host-DMA copies (e.g., Y+UV planes or multiple videos in one compositor batch)
// can pipeline their CmdCopyBuffer transfers behind a single barrier.
typedef struct {
    size_t offset;
    int needs_flush_before;
} rn_bounce_alloc;

static inline size_t rn_bounce_align_up(size_t value, size_t align) {
    if (align <= 1u || (align & (align - 1u)) != 0u) return value;
    if (value > SIZE_MAX - (align - 1u)) return SIZE_MAX;
    return (value + (align - 1u)) & ~(align - 1u);
}

// Reserve `span_bytes` inside `[0, bounce_cap)` advancing `*cursor_io`.
// Returns 1 on success (setting `out->offset` and whether previous buffered
// copies must be flushed to their target images first), or 0 if `span_bytes`
// cannot fit in `bounce_cap`.
static inline int rn_bounce_suballoc(size_t *cursor_io,
                                     size_t span_bytes,
                                     size_t bounce_cap,
                                     rn_bounce_alloc *out) {
    if (!cursor_io || !out || !span_bytes || span_bytes > bounce_cap)
        return 0;
    const size_t aligned = rn_bounce_align_up(*cursor_io, RN_BOUNCE_OFFSET_ALIGN);
    if (aligned <= bounce_cap && span_bytes <= bounce_cap - aligned) {
        out->offset = aligned;
        out->needs_flush_before = 0;
        *cursor_io = aligned + span_bytes;
        return 1;
    }
    // Wrap to offset 0 after caller flushes prior pending bounce copies.
    out->offset = 0;
    out->needs_flush_before = 1;
    *cursor_io = span_bytes;
    return 1;
}

#ifdef __cplusplus
}
#endif

#endif
