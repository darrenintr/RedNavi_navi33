// SPDX-License-Identifier: BSD-3-Clause
#ifndef RN_VT_CBR_H
#define RN_VT_CBR_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

// VT ConstantBitRate also requires filler on small pictures. Count final
// length-prefixed bytes, carrying fractional bytes and IDR excess across
// pictures. The VT adapter accepts 1..240 fps and at most 200 Mbit/s.
static inline size_t rn_vt_cbr_padding(int64_t *credit, uint64_t bps, uint32_t fps,
                                       size_t bytes, bool hevc) {
    if (!credit || !fps || fps > 240 || !bps || bps > 200000000 || bytes > UINT32_MAX) return 0;
    int64_t scale = 8 * (int64_t)fps;
    int64_t balance = *credit + (int64_t)bps - (int64_t)bytes * scale;
    // Carry at most one second of excess. The accumulator is in bits * fps.
    int64_t debtLimit = -(int64_t)bps * fps;
    *credit = balance < debtLimit ? debtLimit : balance;
    int64_t available = balance / scale;
    if (available < (hevc ? 7 : 6)) return 0;
    *credit = balance % scale;
    return (size_t)available;
}

// ISO/IEC 14496 length prefix, FD_NUT (HEVC 38) or filler_data (AVC 12),
// ff_byte payload and rbsp_trailing_bits. Never split a NAL across samples.
static inline bool rn_vt_write_filler(uint8_t *dst, size_t capacity, size_t size, bool hevc) {
    if (!dst || size > capacity || size > UINT32_MAX || size < (hevc ? 7u : 6u)) return false;
    uint32_t n = (uint32_t)size - 4;
    dst[0] = (uint8_t)(n >> 24);
    dst[1] = (uint8_t)(n >> 16);
    dst[2] = (uint8_t)(n >> 8);
    dst[3] = (uint8_t)n;
    dst[4] = hevc ? (38u << 1) : 12u;
    if (hevc) dst[5] = 1;
    size_t payload = hevc ? 6u : 5u;
    memset(dst + payload, 0xff, size - payload - 1);
    dst[size - 1] = 0x80;
    return true;
}

#endif
