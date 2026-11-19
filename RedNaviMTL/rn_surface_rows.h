// Copy only pixel payload. Callers validate the plane dimensions and pitches.
#pragma once
#include "rn_profile.h"
#include <stddef.h>
#include <string.h>

typedef struct {
    uint64_t compare_ns, copy_ns;
} rn_row_times;

typedef struct { size_t first, end; } rn_row_damage;

// Dense output is cheaper to copy in bulk. Sampling only chooses how to
// copy: a row is skipped solely after a complete equality comparison.
static inline int rn_surface_writeback_compare(const uint8_t *dst, size_t dst_pitch,
                                               const uint8_t *src, size_t src_pitch,
                                               size_t row, size_t rows) {
    if (rows < 3) return 1;
    const size_t mid = rows / 2, last = rows - 1;
    return memcmp(dst, src, row) == 0 ||
        memcmp(dst + mid * dst_pitch, src + mid * src_pitch, row) == 0 ||
        memcmp(dst + last * dst_pitch, src + last * src_pitch, row) == 0;
}

// A packed span is compared/copied as a unit. For padded images each row
// is independent. The return value counts the bytes actually copied.
static inline size_t rn_copy_texture_rows(uint8_t *dst, size_t dst_pitch, const uint8_t *src,
                                          size_t src_pitch, size_t row, size_t rows, int compare,
                                          rn_row_times *times, rn_row_damage *damage) {
    if (damage) *damage = (rn_row_damage){rows, 0};
    if (!damage && src_pitch == row && dst_pitch == row) {
        row *= rows;
        rows = 1;
    }
    size_t copied = 0;
    for (size_t y = 0; y < rows; y++) {
        if (compare) {
            uint64_t start = times ? rn_profile_now() : 0;
            int equal = memcmp(dst + y * dst_pitch, src + y * src_pitch, row) == 0;
            if (times) times->compare_ns += rn_profile_now() - start;
            if (equal) continue;
        }
        uint64_t start = times ? rn_profile_now() : 0;
        memcpy(dst + y * dst_pitch, src + y * src_pitch, row);
        if (times) times->copy_ns += rn_profile_now() - start;
        copied += row;
        if (damage) {
            if (damage->first == rows) damage->first = y;
            damage->end = y + 1;
        }
    }
    return copied;
}
