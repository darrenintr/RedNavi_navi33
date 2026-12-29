// SPDX-License-Identifier: BSD-3-Clause
// Host RAM only. Count issued payload, never PCIe traffic or displayed FPS.
#include "../RedNaviAccel2/scanout_delta.h"
#include "rn_frame_stats.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(__x86_64__)
namespace {
constexpr size_t width = 1920, height = 1080, pitch = width * 4, bytes = pitch * height;
constexpr size_t paddedPitch = pitch + 64;
constexpr size_t wideWidth = 2 * width, wideHeight = 2 * height;
// The crop and odd pitch exercise source loads at different alignments.
constexpr size_t widePitch = wideWidth * 4 + 41, wideCrop = 3;
constexpr unsigned warmup = 12, frames = 120;
alignas(64) uint8_t src[widePitch * wideHeight + wideCrop];
alignas(64) uint8_t dst[2][3][paddedPitch * height];
alignas(64) uint8_t storage[rn_scanout::ScanoutDelta::storageBytes(bytes)];

uint64_t scalarPair(uint64_t pair) {
    using rn_scanout::packArgb2101010ToBgra8;
    return packArgb2101010ToBgra8(static_cast<uint32_t>(pair)) |
           (static_cast<uint64_t>(packArgb2101010ToBgra8(pair >> 32)) << 32);
}

// Timing ratios within each pair reduce the effect of CPU frequency changes.
template<typename A, typename B>
void compare(const char *name, A before, B after, size_t outPitch = pitch) {
    if (outPitch < pitch || outPitch > paddedPitch) std::abort();
    const size_t paddingBytes = outPitch - pitch;
    uint8_t padding[paddedPitch - pitch];
    if (paddingBytes) {
        std::memset(padding, 0xa5, sizeof(padding));
        for (auto &path : dst) for (auto &out : path) for (size_t y = 0; y < height; ++y)
            std::memcpy(out + y * outPitch + pitch, padding, paddingBytes);
    }
    double us[2][frames] {}, ratio[frames] {};
    for (unsigned frame = 0; frame < warmup + frames; ++frame) {
        const unsigned s = frame % 3;
        src[(frame * 764897u) % bytes] ^= 0xad;
        for (unsigned pass = 0; pass < 2; ++pass) {
            const unsigned b = (frame + pass) & 1;
            // Both paths replace every pixel. Swap their destination sets
            // after each slot has run in both orders to balance address bias.
            uint8_t *out = dst[(b + frame / 6) & 1][s];
            const auto start = std::chrono::steady_clock::now();
            const bool ok = b ? after(out) : before(out);
            __asm__ volatile("sfence" ::: "memory");
            const auto end = std::chrono::steady_clock::now();
            if (!ok) std::abort();
            if (frame >= warmup)
                us[b][frame - warmup] = std::chrono::duration<double, std::micro>(end - start).count();
        }
        if (std::memcmp(dst[0][s], dst[1][s], outPitch * height)) std::abort();
        if (paddingBytes) {
            // Both frames must retain the original padding.
            for (size_t y = 0; y < height; ++y)
                if (std::memcmp(dst[0][s] + y * outPitch + pitch, padding, paddingBytes)) std::abort();
        }
        if (frame >= warmup) {
            const unsigned i = frame - warmup;
            ratio[i] = us[1][i] / us[0][i];
        }
    }
    for (auto &path : us) std::qsort(path, frames, sizeof(double), compareDouble);
    std::qsort(ratio, frames, sizeof(double), compareDouble);
    std::printf("%-29s %7.1f/%7.1f/%7.1f   %7.1f/%7.1f/%7.1f   %5.1f%%\n", name,
                percentile(us[0], frames, 50), percentile(us[0], frames, 95), percentile(us[0], frames, 99),
                percentile(us[1], frames, 50), percentile(us[1], frames, 95), percentile(us[1], frames, 99),
                (1.0 - percentile(ratio, frames, 50)) * 100.0);
}

void padded720p(const char *name, bool convert, bool pext) {
    compare(name, [=](uint8_t *out) {
        return rn_scanout::copyScaledRows(out, pitch, src, pitch, width, height, 1280, 720, convert, pext, false);
    }, [=](uint8_t *out) {
        return rn_scanout::copyScaledRows(out, pitch, src, pitch, width, height, 1280, 720, convert, pext);
    });
}

void padded4k(const char *name, bool convert, bool pext) {
    compare(name, [=](uint8_t *out) {
        return rn_scanout::copyScaledRows(out, paddedPitch, src + wideCrop, widePitch, width, height,
                                          wideWidth, wideHeight, convert, pext, false);
    }, [=](uint8_t *out) {
        return rn_scanout::copyScaledRows(out, paddedPitch, src + wideCrop, widePitch, width, height,
                                          wideWidth, wideHeight, convert, pext);
    }, paddedPitch);
}

// Isolate vertical reuse from horizontal specialization. Include the
// unconverted control even though production does not pair BGRA rows.
template<uint64_t (*convert)(uint64_t)>
void rowPair(const char *name) {
    compare(name, [](uint8_t *out) {
        rn_scanout::streamScaledRows<convert>(out, pitch, src, pitch, width, height, 1280, 720, true);
        return true;
    }, [](uint8_t *out) {
        rn_scanout::streamScaledRows<convert, true>(out, pitch, src, pitch, width, height, 1280, 720, true);
        return true;
    });
}

void scale(size_t sw, size_t sh, bool convert) {
    char name[64];
    std::snprintf(name, sizeof(name), "scale %zux%zu %s", sw, sh, convert ? "l10r to BGRA" : "BGRA");
    const bool pext = rn_scanout::preferPextPacking();
    compare(name, [=](uint8_t *out) {
        rn_scanout::scaleRowsFallback(out, pitch, src, sw * 4, width, height, sw, sh, convert);
        return true;
    }, [=](uint8_t *out) {
        return rn_scanout::copyScaledRows(out, pitch, src, sw * 4, width, height, sw, sh, convert, pext);
    });
}

void run(size_t w, size_t h, bool moving = false) {
    rn_scanout::ScanoutDelta delta;
    double us[2][frames] {};
    size_t saved = 0;
    std::memset(src, 0x57, bytes);
    std::memset(dst, 0, sizeof(dst));
    for (unsigned frame = 0; frame < warmup + frames; ++frame) {
        const unsigned s = frame % 3;
        const rn_dcn_scanout::CpuScanoutSlot slot {s + 1, 1, (s + 1) * bytes, bytes};
        const size_t left = moving ? (frame * 11) % (width - w) : (width - w) / 2;
        const size_t top = moving ? (frame * 7) % (height - h) : (height - h) / 2;
        if (moving) std::memset(src, 0x57, bytes);
        for (size_t y = top; y < top + h; ++y)
            std::memset(src + y * pitch + left * 4, frame, 4 * w);
        for (unsigned pass = 0; pass < 2; ++pass) {
            // Alternate which path sees the source first. Check both after timing.
            const unsigned b = (frame + pass) & 1;
            uint8_t *out = dst[b][s];
            size_t skipped = 0;
            const auto start = std::chrono::steady_clock::now();
            if (!(b && delta.copy(out, src, bytes, slot, storage, sizeof(storage), skipped)) &&
                !rn_scanout::copyPackedRows(out, pitch, src, pitch, pitch, height))
                std::abort();
            __asm__ volatile("sfence" ::: "memory");
            const auto end = std::chrono::steady_clock::now();
            if (frame >= warmup) {
                us[b][frame - warmup] = std::chrono::duration<double, std::micro>(end - start).count();
                saved += skipped;
            }
        }
        for (const auto &path : dst)
            if (std::memcmp(src, path[s], bytes)) std::abort();
    }
    for (auto &path : us) std::qsort(path, frames, sizeof(double), compareDouble);
    std::printf("%4zux%-4zu   %7.1f/%7.1f   %7.1f/%7.1f   %9zu   %8.4f%%%s\n", w, h,
                percentile(us[0], frames, 50), percentile(us[0], frames, 95),
                percentile(us[1], frames, 50), percentile(us[1], frames, 95),
                bytes - saved / frames, 100.0 * saved / (frames * bytes), moving ? " moving" : "");
}
}
#endif

int main(int argc, char **argv) {
#if defined(__x86_64__)
    const bool padded720pOnly = argc == 2 && !std::strcmp(argv[1], "--padded-720p");
    const bool padded4kOnly = argc == 2 && !std::strcmp(argv[1], "--padded-4k");
    const bool pairsOnly = argc == 2 && !std::strcmp(argv[1], "--paired-rows");
    if (argc != 1 && !padded720pOnly && !padded4kOnly && !pairsOnly) return 2;
    std::puts("1920x1080, 3 rotating RAM slots, 12 warmups + 120 checked frames");
    if (argc == 1) {
        std::puts("edit size       full copy         adaptive       bytes/frame   saved   (p50/p95 us)");
        run(0, 0);
        run(1, 1);
        run(64, 64);
        run(32, 32, true);
        run(960, 540);
        run(1280, 720);
        run(width, height);
    }
    uint32_t v = 0x1325f39a;
    for (size_t i = 0; i + sizeof(v) <= sizeof(src); i += sizeof(v)) {
        v = v * 1664525u + 1013904223u;
        std::memcpy(src + i, &v, 4);
    }
    std::puts("1080p output                    reference p50/p95/p99 us    optimized p50/p95/p99 us    paired time saved");
    if (pairsOnly) {
        rowPair<nullptr>("paired rows BGRA control");
        rowPair<rn_scanout::packArgb2101010Pair>("paired rows l10r");
        if (rn_scanout::preferPextPacking()) rowPair<rn_scanout::packArgb2101010Pext>("paired rows PEXT");
        return 0;
    }
    if (padded4kOnly) {
        padded4k("padded 4K BGRA 2:1", false, false);
        padded4k("padded 4K l10r 2:1", true, false);
        if (rn_scanout::preferPextPacking()) padded4k("padded 4K PEXT 2:1", true, true);
        return 0;
    }
    padded720p("padded 720p BGRA 3:2", false, false);
    padded720p("padded 720p l10r 3:2", true, false);
    if (rn_scanout::preferPextPacking()) padded720p("padded 720p PEXT 3:2", true, true);
    if (padded720pOnly) return 0;
    auto paired = [](uint8_t *out) {
        return rn_scanout::copyL10rToBgraRows(out, pitch, src, pitch, width, height);
    };
    compare("l10r scalar vs paired", [](uint8_t *out) {
        return rn_scanout::copyPackedRows<scalarPair>(out, pitch, src, pitch, pitch, height);
    }, paired);
    if (rn_scanout::preferPextPacking()) {
        compare("l10r paired vs PEXT", paired, [](uint8_t *out) {
            return rn_scanout::copyL10rToBgraRows(out, pitch, src, pitch, width, height, true);
        });
    }
    scale(1280, 720, false);
    scale(1920, 900, false);
    scale(2560, 1440, false);
    scale(3840, 2160, false);
    scale(1280, 720, true);
#else
    (void)argc; (void)argv;
    std::puts("scanout streaming benchmark requires x86_64");
#endif
}
