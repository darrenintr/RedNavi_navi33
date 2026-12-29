// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace rn_scanout {
#if defined(__x86_64__)
// A specialization keeps the identity path free of indirect calls without
// a constexpr address comparison on sanitizer-instrumented functions.
template<uint64_t (*convert)(uint64_t)>
inline uint64_t convertPair(uint64_t word) { return convert(word); }
template<>
inline uint64_t convertPair<nullptr>(uint64_t word) { return word; }

enum class HorizontalSampling { packed, fractional, half };

// The copy paths supply whole, aligned WC lines. The unscaled instantiations
// use one 64-bit source load per store and have no resampling arithmetic.
template<uint64_t (*convert)(uint64_t) = nullptr, HorizontalSampling sample = HorizontalSampling::packed>
inline void streamLines(uint8_t *dst, const uint8_t *src, size_t bytes, uint64_t step = 0) {
    uint64_t *out = reinterpret_cast<uint64_t *>(dst);
    uint64_t pos = 0;
    for (size_t i = 0; i < bytes; i += 64) {
#if defined(__clang__)
#pragma clang loop unroll(full)
#endif
        for (unsigned j = 0; j < 8; ++j) {
            uint64_t word;
            if constexpr (sample == HorizontalSampling::fractional) {
                uint32_t lo, hi;
                __builtin_memcpy(&lo, src + (pos >> 32) * 4, sizeof(lo));
                pos += step;
                __builtin_memcpy(&hi, src + (pos >> 32) * 4, sizeof(hi));
                pos += step;
                word = lo | (static_cast<uint64_t>(hi) << 32);
            } else if constexpr (sample == HorizontalSampling::half) {
                // floor(2*x) selects even pixels. Each 64-byte output
                // line samples 128 bytes of the source row at fixed offsets.
                uint32_t lo, hi;
                const uint8_t *pair = src + 2 * i + 16 * j;
                __builtin_memcpy(&lo, pair, sizeof(lo));
                __builtin_memcpy(&hi, pair + 8, sizeof(hi));
                word = lo | (static_cast<uint64_t>(hi) << 32);
            } else {
                __builtin_memcpy(&word, src + i + 8 * j, sizeof(word));
            }
            word = convertPair<convert>(word);
            __asm__ volatile("movnti %1, %0" : "=m"(out[i / 8 + j]) : "r"(word));
        }
    }
}
#endif

// Do not use the kernel's general-purpose memcpy on a write-combined BAR.
// Complete 64-byte lines with integer streaming stores, without reading the
// destination or borrowing userspace SIMD state. The presenter fences once.
template<uint64_t (*convert)(uint64_t) = nullptr>
inline bool copyPackedRows(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                           size_t bytes, size_t rows) {
#if defined(__x86_64__)
    if (!dst || !src || !bytes || !rows || ((reinterpret_cast<uintptr_t>(dst) | dstPitch | bytes) & 63u) ||
        bytes > dstPitch || bytes > srcPitch || dstPitch > SIZE_MAX / rows || srcPitch > SIZE_MAX / rows)
        return false;
    for (size_t y = 0; y < rows; ++y)
        streamLines<convert>(dst + y * dstPitch, src + y * srcPitch, bytes);
    return true;
#else
    (void)dst; (void)dstPitch; (void)src; (void)srcPitch; (void)bytes; (void)rows;
    return false;
#endif
}

constexpr uint32_t packArgb2101010ToBgra8(uint32_t p) {
    return (p >> 30) * 0x55000000u | ((p >> 6) & 0x00ff0000u) |
           ((p >> 4) & 0x0000ff00u) | ((p >> 2) & 0x000000ffu);
}

// Operate on two independent 32-bit lanes. Mask after each shift so no
// channel crosses a lane boundary. A2 * 85 fits in its own high byte.
constexpr uint64_t packArgb2101010Pair(uint64_t p) {
    const uint64_t a = (p >> 6) & 0x0300000003000000ull;
    return a * 85u | ((p >> 6) & 0x00ff000000ff0000ull) |
           ((p >> 4) & 0x0000ff000000ff00ull) | ((p >> 2) & 0x000000ff000000ffull);
}

// Select once at device setup. Only use the PEXT implementation on the
// Intel BMI2 path measured here. Other x86_64 CPUs keep the shift masks.
inline bool preferPextPacking() {
#if defined(__x86_64__)
    uint32_t a = 0, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (a < 7 || b != 0x756e6547u || d != 0x49656e69u || c != 0x6c65746eu) return false; // GenuineIntel
    a = 7;
    c = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    return (b & (1u << 8)) != 0; // CPUID 7.0 EBX.BMI2
#else
    return false;
#endif
}

#if defined(__x86_64__)
inline uint64_t packArgb2101010Pext(uint64_t p) {
    // Gather the top 8 bits of each color and both alpha bits per pixel.
    // Separate the two 26-bit groups, then expand each A2 to A8 in place.
    uint64_t packed;
    __asm__("pextq %2, %1, %0" : "=r"(packed) : "r"(p), "r"(0xffcff3fcffcff3fcull));
    const uint64_t lanes = (packed & 0x03ffffffu) | ((packed << 6) & 0xffffffff00000000ull);
    return lanes + 84u * (lanes & 0x0300000003000000ull);
}
#endif

// Streaming integer conversion for 'l10r' (ARGB2101010 -> BGRA8888) into a
// write-combined scanout BAR: packs pairs of pixels into 64-bit movnti stores
// completing full 64-byte write-combining lines without touching FPU/SIMD state.
inline bool copyL10rToBgraRows(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                               size_t width, size_t rows, bool usePext = false) {
    if (width > SIZE_MAX / 4u) return false;
#if defined(__x86_64__)
    if (usePext)
        return copyPackedRows<packArgb2101010Pext>(dst, dstPitch, src, srcPitch, width * 4u, rows);
#else
    (void)usePext;
#endif
    return copyPackedRows<packArgb2101010Pair>(dst, dstPitch, src, srcPitch, width * 4u, rows);
}

#if defined(__x86_64__)
// Rounding the 32.32 step up preserves floor(x * srcWidth / width).
// For x < width <= 65536 the accumulated error is strictly less than
// 1 / width, the smallest nonzero distance to the next integer sample.
constexpr uint64_t scaleStep(size_t srcWidth, size_t width) {
    return ((uint64_t(srcWidth) << 32) + width - 1) / width;
}

// For 3:2 enlargement floor(2*x/3) maps ABCD to AABCCD. Convert each
// input pair just once, then duplicate in registers. Whole output lines
// imply a multiple of 48 output pixels and 32 source pixels at this ratio.
template<uint64_t (*convert)(uint64_t), bool duplicate = false>
inline void streamThreeHalves(uint8_t *dst, const uint8_t *src, size_t srcWidth, size_t pitch = 0) {
    uint64_t *out = reinterpret_cast<uint64_t *>(dst);
    for (size_t x = 0; x < srcWidth; x += 4, out += 3) {
        uint64_t ab, cd;
        __builtin_memcpy(&ab, src + 4 * x, sizeof(ab));
        __builtin_memcpy(&cd, src + 4 * x + 8, sizeof(cd));
        ab = convertPair<convert>(ab);
        cd = convertPair<convert>(cd);
        const uint64_t aa = (ab << 32) | static_cast<uint32_t>(ab);
        const uint64_t bc = (ab >> 32) | (cd << 32);
        __asm__ volatile("movnti %1, %0" : "=m"(out[0]) : "r"(aa));
        __asm__ volatile("movnti %1, %0" : "=m"(out[1]) : "r"(bc));
        __asm__ volatile("movnti %1, %0" : "=m"(out[2]) : "r"(cd));
        if constexpr (duplicate) {
            uint64_t *below = out + pitch / sizeof(*out);
            __asm__ volatile("movnti %1, %0" : "=m"(below[0]) : "r"(aa));
            __asm__ volatile("movnti %1, %0" : "=m"(below[1]) : "r"(bc));
            __asm__ volatile("movnti %1, %0" : "=m"(below[2]) : "r"(cd));
        }
    }
}

template<uint64_t (*convert)(uint64_t), bool shareRows = false>
inline void streamScaledRows(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                             size_t width, size_t height, size_t srcWidth, size_t srcHeight,
                             bool specialize) {
    const bool threeHalves = specialize && srcWidth * 3 == width * 2;
    const bool half = specialize && srcWidth == width * 2;
    // For exact 3:2 on both axes, rows AB become AAB. On converted
    // images compute row A once and stream the same registers into two
    // aligned WC rows. Never use one destination row as a source.
    if constexpr (shareRows) {
        if (threeHalves && srcHeight * 3 == height * 2) {
            for (size_t y = 0; y < srcHeight; y += 2) {
                uint8_t *out = dst + y / 2 * 3 * dstPitch;
                const uint8_t *row = src + y * srcPitch;
                streamThreeHalves<convert, true>(out, row, srcWidth, dstPitch);
                streamThreeHalves<convert>(out + 2 * dstPitch, row + srcPitch, srcWidth);
            }
            return;
        }
    }
    const uint64_t step = scaleStep(srcWidth, width);
    for (size_t y = 0; y < height; ++y) {
        const uint8_t *row = src + (y * srcHeight / height) * srcPitch;
        if (threeHalves) streamThreeHalves<convert>(dst + y * dstPitch, row, srcWidth);
        else if (srcWidth == width) streamLines<convert>(dst + y * dstPitch, row, width * 4);
        else if (half) streamLines<convert, HorizontalSampling::half>(dst + y * dstPitch, row, width * 4);
        else streamLines<convert, HorizontalSampling::fractional>(dst + y * dstPitch, row, width * 4, step);
    }
}

inline bool copyScaledRows(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                           size_t width, size_t height, size_t srcWidth, size_t srcHeight,
                           bool convert, bool usePext, bool specialize = true) {
    if (!dst || !src || !width || width > 65536 || !height || height > UINT32_MAX ||
        !srcWidth || srcWidth > UINT32_MAX || !srcHeight || srcHeight > UINT32_MAX ||
        ((reinterpret_cast<uintptr_t>(dst) | dstPitch | (width * 4)) & 63u) ||
        dstPitch < width * 4 || srcPitch < srcWidth * 4 ||
        dstPitch > SIZE_MAX / height || srcPitch > SIZE_MAX / srcHeight) return false;
    if (!convert)
        streamScaledRows<nullptr>(dst, dstPitch, src, srcPitch, width, height, srcWidth, srcHeight, specialize);
    else if (usePext)
        streamScaledRows<packArgb2101010Pext, true>(dst, dstPitch, src, srcPitch, width, height, srcWidth, srcHeight, specialize);
    else
        streamScaledRows<packArgb2101010Pair, true>(dst, dstPitch, src, srcPitch, width, height, srcWidth, srcHeight, specialize);
    return true;
}
#endif

// Original nearest-neighbor path for validated layouts that cannot use WC
// streaming. Keep the same rounding rule for reference and fallback copies.
inline void scaleRowsFallback(uint8_t *dst, size_t dstPitch, const uint8_t *src, size_t srcPitch,
                              size_t width, size_t height, size_t srcWidth, size_t srcHeight, bool convert) {
    const uint64_t xStep = srcWidth / width, xRemainder = srcWidth % width;
    for (size_t y = 0; y < height; ++y) {
        const uint8_t *row = src + (uint64_t(y) * srcHeight / height) * srcPitch;
        uint64_t xx = 0, fraction = 0;
        for (size_t x = 0; x < width; ++x) {
            uint32_t px;
            __builtin_memcpy(&px, row + 4 * xx, sizeof(px));
            if (convert) px = packArgb2101010ToBgra8(px);
            __builtin_memcpy(dst + y * dstPitch + 4 * x, &px, sizeof(px));
            xx += xStep;
            fraction += xRemainder;
            if (fraction >= width) {
                fraction -= width;
                ++xx;
            }
        }
    }
}
}
