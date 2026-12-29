// SPDX-License-Identifier: BSD-3-Clause
#ifndef RN_GVA_BITSTREAM_H
#define RN_GVA_BITSTREAM_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// Copy one complete, pre-encoded H.264 access unit verbatim from src to ring
// at byte offset start, wrapping at most once. The caller tracks free space
// and must leave at least one byte unused. All pointers are required. The
// capacity-byte ring, length-byte source and two outputs must not overlap.
//
// Return 0 with the next byte offset in *end_out and length * 8 in *bits_out.
// Return -EINVAL for a null pointer, zero length or start >= capacity,
// -EOVERFLOW if start + length or length * 8 exceeds UINT32_MAX, or
// -ENOSPC if length >= capacity. On failure leave the ring unchanged and
// set *end_out to start and *bits_out to zero for each nonnull output.
static inline int rn_gva_write_access_unit(uint8_t *ring, uint32_t capacity,
                                           uint32_t start, const uint8_t *src,
                                           size_t length, uint32_t *end_out,
                                           uint32_t *bits_out) {
    int error = 0;
    if (!ring || !src || !end_out || !bits_out || !length || start >= capacity)
        error = -EINVAL;
    else if (length > UINT32_MAX / 8u || length > UINT32_MAX - start)
        error = -EOVERFLOW;
    else if (length >= capacity)
        error = -ENOSPC;

    if (error) {
        if (end_out) *end_out = start;
        if (bits_out) *bits_out = 0;
        return error;
    }

    const uint32_t bytes = (uint32_t)length;
    const uint32_t end = start + bytes;
    const uint32_t first = end <= capacity ? bytes : capacity - start;
    memcpy(ring + start, src, first);
    if (first < bytes)
        memcpy(ring, src + first, bytes - first);

    *end_out = end < capacity ? end : end - capacity;
    *bits_out = bytes * 8u;
    return 0;
}

#endif
