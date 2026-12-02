// Copy only pixel payload. Callers validate the plane dimensions and pitches.
#pragma once
#include "rn_profile.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint64_t lo, hi;
} rn_surface_digest;

static inline int rn_surface_digest_equal(rn_surface_digest a, rn_surface_digest b) {
    return a.lo == b.lo && a.hi == b.hi;
}

static inline uint64_t rn_surface_rotl64(uint64_t x, unsigned r) {
    return (x << r) | (x >> (64u - r));
}

static inline uint64_t rn_surface_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

// 128-bit content digest over only the active `row` payload bytes of each row,
// skipping row padding `[row, pitch)`. Used to verify whether an IOSurface's
// pixels changed when its seed remained equal during host-DMA warmup and audits.
static inline rn_surface_digest rn_surface_content_hash(const uint8_t *src, size_t pitch,
                                                        size_t row, size_t rows) {
    uint64_t s0 = 0x9e3779b97f4a7c15ull ^ (uint64_t)row;
    uint64_t s1 = 0xbf58476d1ce4e5b9ull ^ (uint64_t)rows;
    uint64_t s2 = 0x94d049bb133111ebull ^ ((uint64_t)row * 0x517cc1b727220a95ull);
    uint64_t s3 = 0x2545f4914f6cdd1dull ^ ((uint64_t)rows * 0x9e3779b97f4a7c15ull);
    if (!src || !row || !rows || pitch < row)
        return (rn_surface_digest){rn_surface_mix64(s0 ^ s2), rn_surface_mix64(s1 ^ s3)};
    if (pitch == row) {
        row *= rows;
        rows = 1;
    }
    const uint64_t k0 = 0x9e3779b185ebca87ull;
    const uint64_t k1 = 0xc2b2ae3d27d4eb4full;
    const uint64_t k2 = 0x165667b19e3779f9ull;
    const uint64_t k3 = 0x85ebca77c2b2ae63ull;
    for (size_t y = 0; y < rows; y++) {
        const uint8_t *p = src + y * pitch;
        size_t n = row;
        while (n >= 32) {
            uint64_t v0, v1, v2, v3;
            memcpy(&v0, p, 8);
            memcpy(&v1, p + 8, 8);
            memcpy(&v2, p + 16, 8);
            memcpy(&v3, p + 24, 8);
            s0 = rn_surface_rotl64(s0 ^ (v0 * k0), 27) * k1;
            s1 = rn_surface_rotl64(s1 ^ (v1 * k1), 29) * k2;
            s2 = rn_surface_rotl64(s2 ^ (v2 * k2), 31) * k3;
            s3 = rn_surface_rotl64(s3 ^ (v3 * k3), 23) * k0;
            p += 32;
            n -= 32;
        }
        while (n >= 8) {
            uint64_t v;
            memcpy(&v, p, 8);
            s0 = rn_surface_rotl64(s0 ^ (v * k0), 27) * k1;
            p += 8;
            n -= 8;
        }
        if (n) {
            uint64_t tail = 0;
            memcpy(&tail, p, n);
            s1 = rn_surface_rotl64(s1 ^ ((tail ^ ((uint64_t)n << 56)) * k1), 29) * k2;
        }
        s2 = rn_surface_rotl64(s2 ^ s0, 19) * k2;
        s3 = rn_surface_rotl64(s3 ^ s1, 21) * k3;
    }
    const uint64_t lo = rn_surface_mix64(s0 ^ (s2 * k0) ^ (s1 >> 17));
    const uint64_t hi = rn_surface_mix64(s1 ^ (s3 * k1) ^ (s0 >> 19) ^ lo);
    return (rn_surface_digest){lo, hi};
}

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

// Every step-th row is compared (phase picks the residue class this check covers) and the first
// difference ends it. step 0 compares every row. Returns 1 when all sampled rows are equal.
#define RN_CLIENT_SAMPLE_STEP 4u
static inline int rn_rows_sample_equal(const uint8_t *dst, size_t dst_pitch, const uint8_t *src,
                                       size_t src_pitch, size_t row, size_t rows, unsigned step, unsigned phase) {
    if (!step) step = 1;
    for (size_t y = phase % step; y < rows; y += step)
        if (memcmp(dst + y * dst_pitch, src + y * src_pitch, row) != 0) return 0;
    return 1;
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
