// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Pure layout checks for NV12/P010 output planes inside one host allocation.

#ifndef RN_VIDEO_LAYOUT_H
#define RN_VIDEO_LAYOUT_H

#include <errno.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Callers validate the active rows and own both planes. Only bulk-copy
// disjoint, tightly packed planes. Never touch padding or the next plane.
static inline void rn_video_copy_plane(uint8_t *dst, size_t dst_stride,
                                       const uint8_t *src, size_t src_stride,
                                       size_t row_bytes, uint32_t rows) {
    if (!rows || !row_bytes || (dst == src && dst_stride == src_stride)) return;
    if (dst_stride == row_bytes && src_stride == row_bytes) {
        size_t bytes;
        if (__builtin_mul_overflow(row_bytes, (size_t)rows, &bytes)) return;
        uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
        if ((d > s ? d - s : s - d) >= bytes) {
            memcpy(dst, src, bytes);
            return;
        }
    }
    size_t dst_span = 0, src_span = 0;
    if (!__builtin_mul_overflow(dst_stride, (size_t)(rows - 1u), &dst_span) &&
        !__builtin_add_overflow(dst_span, row_bytes, &dst_span) &&
        !__builtin_mul_overflow(src_stride, (size_t)(rows - 1u), &src_span) &&
        !__builtin_add_overflow(src_span, row_bytes, &src_span)) {
        uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
        if ((d >= s && d - s >= src_span) || (s > d && s - d >= dst_span)) {
            for (uint32_t r = 0; r < rows; r++)
                memcpy(dst + (size_t)r * dst_stride, src + (size_t)r * src_stride, row_bytes);
            return;
        }
    }
    for (uint32_t r = 0; r < rows; r++)
        memmove(dst + (size_t)r * dst_stride, src + (size_t)r * src_stride, row_bytes);
}

// Return -EINVAL for unusable output, 0 for a valid CPU copy, 1 for a bounded import.
// base/capacity describe the allocation holding both planes (0/0 when unknown).
static inline int rn_video_import_span(uintptr_t base, size_t capacity,
                                       uintptr_t y, size_t ys, uintptr_t uv, size_t uvs,
                                       uint32_t w, uint32_t h, unsigned depth,
                                       size_t addr_align, size_t size_align,
                                       uintptr_t *start, size_t *span) {
    if (!w || !h || !y || !uv || (depth != 8 && depth != 10) || !start || !span) return -EINVAL;
    size_t b = depth == 8 ? 1u : 2u, chroma_rows = h / 2u + h % 2u;
    uint64_t yrow = (uint64_t)w * b, uvrow = ((uint64_t)w / 2 + w % 2u) * 2 * b;
    if (ys > INT_MAX || uvs > INT_MAX || ys < yrow || uvs < uvrow) return -EINVAL;
    size_t y_active, uv_active;
    if (__builtin_mul_overflow(ys, (size_t)h - 1, &y_active) ||
        __builtin_mul_overflow(uvs, chroma_rows - 1, &uv_active) ||
        __builtin_add_overflow(y_active, (size_t)yrow, &y_active) ||
        __builtin_add_overflow(uv_active, (size_t)uvrow, &uv_active) ||
        y_active > UINTPTR_MAX - y || uv_active > UINTPTR_MAX - uv ||
        (uv < y + y_active && y < uv + uv_active)) return -EINVAL;
    if (!base && !capacity) return 0;
    if (!base || !capacity || capacity > UINTPTR_MAX - base || y < base || uv < base ||
        y + y_active > base + capacity || uv + uv_active > base + capacity) return -EINVAL;
    // FFmpeg may stage and copy entire strides. Missing tail padding is fine only for our visible-row copy.
    size_t y_bytes, uv_bytes;
    if (__builtin_mul_overflow(ys, (size_t)h, &y_bytes) ||
        __builtin_mul_overflow(uvs, chroma_rows, &uv_bytes) ||
        y_bytes > base + capacity - y || uv_bytes > base + capacity - uv ||
        (uv < y + y_bytes && y < uv + uv_bytes)) return 0;
    if (uv < y || !addr_align || (addr_align & (addr_align - 1)) ||
        !size_align || (size_align & (size_align - 1))) return 0;
    uintptr_t lo = y & ~(uintptr_t)(addr_align - 1);
    size_t align = addr_align > size_align ? addr_align : size_align;
    if (lo < base || (y - lo) % 4 || (uv - lo) % 4 || ys % b || uvs % (2 * b)) return 0;
    size_t n = uv + uv_bytes - lo;
    if (n > SIZE_MAX - (align - 1)) return 0;
    n = (n + align - 1) & ~(align - 1);
    if (n > (base + capacity) - lo) return 0;
    *start = lo;
    *span = n;
    return 1;
}

#endif
