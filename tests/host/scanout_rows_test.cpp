// SPDX-License-Identifier: BSD-3-Clause
#include "../../RedNaviAccel2/scanout_delta.h"
#include <cassert>
#include <cstring>

#if defined(__x86_64__)
static void checkConversion() {
    using rn_scanout::copyL10rToBgraRows;
    using rn_scanout::packArgb2101010ToBgra8;
    const bool havePext = rn_scanout::preferPextPacking();
    // Cover all channel values and independent alpha combinations in the
    // two lanes, with a cropped, unaligned input and untouched output padding.
    alignas(64) uint8_t dst[16 * 192], src[16 * 137];
    for (unsigned base = 0; base < 1024; base += 32) {
        uint32_t expected[16][32];
        for (unsigned y = 0; y < 16; ++y) {
            for (unsigned x = 0; x < 32; ++x) {
                const uint32_t c = base + x;
                const uint32_t a = (x & 1) ? y >> 2 : y & 3;
                const uint32_t px = (a << 30) | (c << 20) | ((1023 - c) << 10) | ((c * 73) & 1023);
                std::memcpy(src + 137 * y + 3 + 4 * x, &px, 4);
                expected[y][x] = packArgb2101010ToBgra8(px);
            }
        }
        for (unsigned pass = 0; pass <= unsigned(havePext); ++pass) {
            std::memset(dst, 0xcc, sizeof(dst));
            assert(copyL10rToBgraRows(dst, 192, src + 3, 137, 32, 16, pass != 0));
            __asm__ volatile("sfence" ::: "memory");
            for (unsigned y = 0; y < 16; ++y) {
                assert(!std::memcmp(dst + 192 * y, expected[y], sizeof(expected[y])));
                for (unsigned i = 128; i < 192; ++i) assert(dst[192 * y + i] == 0xcc);
            }
        }
    }
    assert(!copyL10rToBgraRows(dst, 192, src, 137, SIZE_MAX / 4 + 17, 1));
    assert(!copyL10rToBgraRows(dst, 192, src, 137, 31, 1));
}

static void checkScaling() {
    using namespace rn_scanout;
    constexpr size_t widths[] = {1, 3, 16, 48, 1366, 1920, 3840, 65520, 65535, 65536};
    constexpr size_t inputs[] = {1, 2, 3, 7, 15, 32, 63, 1280, 1920, 2560, 8192, 65535, UINT32_MAX};
    for (size_t w : widths) for (size_t sw : inputs) {
        const uint64_t step = scaleStep(sw, w);
        for (uint64_t x = 0; x < w; ++x) assert((x * step >> 32) == x * sw / w);
    }

    // Padded, cropped source and destination. Check both implementations
    // against direct integer division, including padding and guard columns.
    constexpr size_t sp = 337, dp = 448;
    alignas(64) uint8_t src[sp * 15], dst[dp * 13], expected[sizeof(dst)];
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = static_cast<uint8_t>(i * 37 + i / 29);
    const bool havePext = preferPextPacking();
    struct Size { size_t sw, sh, w, h; };
    constexpr Size sizes[] = {{1, 1, 16, 13}, {32, 7, 32, 13}, {81, 15, 48, 7}, {37, 11, 96, 13},
                              {64, 15, 96, 1}, {39, 13, 16, 13}, {17, 1, 96, 5},
                              {32, 2, 48, 3}, {64, 8, 96, 12}, {32, 8, 48, 11}, {64, 8, 96, 13},
                              {63, 8, 96, 12}, {65, 8, 96, 12},
                              {32, 2, 16, 1}, {64, 13, 32, 13}, {64, 13, 32, 8},
                              {64, 5, 32, 13}, {63, 13, 32, 8}, {65, 13, 32, 8}};
    for (auto size : sizes) for (unsigned pass = 0; pass < (havePext ? 3u : 2u); ++pass) {
        const auto [sw, sh, w, h] = size;
        std::memset(expected, 0xcc, sizeof(expected));
        for (size_t y = 0; y < h; ++y) for (size_t x = 0; x < w; ++x) {
            uint32_t px;
            std::memcpy(&px, src + 3 + y * sh / h * sp + x * sw / w * 4, 4);
            if (pass) px = packArgb2101010ToBgra8(px);
            std::memcpy(expected + y * dp + x * 4, &px, 4);
        }
        const bool specializationModes[] = {false, true};
        for (bool specialize : specializationModes) {
            std::memset(dst, 0xcc, sizeof(dst));
            assert(copyScaledRows(dst, dp, src + 3, sp, w, h, sw, sh, pass != 0, pass == 2, specialize));
            __asm__ volatile("sfence" ::: "memory");
            assert(!std::memcmp(dst, expected, sizeof(dst)));
        }
        std::memset(dst, 0xcc, sizeof(dst));
        scaleRowsFallback(dst, dp, src + 3, sp, w, h, sw, sh, pass != 0);
        assert(!std::memcmp(dst, expected, sizeof(dst)));
    }
    std::memset(dst, 0x39, sizeof(dst));
    assert(!copyScaledRows(dst + 4, dp, src, sp, 16, 8, 21, 8, false, false));
    assert(!copyScaledRows(dst, dp, src, sp, 17, 8, 21, 8, false, false));
    assert(!copyScaledRows(dst, dp, src, sp, 16, 0, 21, 8, false, false));
    assert(!copyScaledRows(dst, dp, src, sp, 16, 8, 85, 8, false, false));
    assert(!copyScaledRows(dst, dp, src, SIZE_MAX, 16, 8, 21, 8, false, false));
    assert(!copyScaledRows(dst, 65552 * 4, src, sp, 65552, 8, 21, 8, false, false));
    for (auto value : dst) assert(value == 0x39);
}

static void checkPadded720p() {
    using namespace rn_scanout;
    // A 7680-byte pitch does not make a 1280-pixel row native. Fill the
    // padding with unrelated bytes and compare every channel of every pixel.
    constexpr size_t sp = 7680, dp = sp + 64, height = 1080;
    alignas(64) static uint8_t src[sp * 720 + 3], dst[dp * height], expected[dp * height];
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = static_cast<uint8_t>(i * 79 + i / 11);
    for (unsigned pass = 0; pass < (preferPextPacking() ? 3u : 2u); ++pass) {
        std::memset(expected, 0xb9, sizeof(expected));
        for (size_t y = 0; y < height; ++y) for (size_t x = 0; x < 1920; ++x) {
            uint32_t pixel;
            std::memcpy(&pixel, src + 3 + (y * 720 / height) * sp + (x * 1280 / 1920) * 4, 4);
            if (pass) pixel = packArgb2101010ToBgra8(pixel);
            std::memcpy(expected + y * dp + 4 * x, &pixel, 4);
        }
        for (unsigned fast = 0; fast < 2; ++fast) {
            std::memset(dst, 0xb9, sizeof(dst));
            assert(copyScaledRows(dst, dp, src + 3, sp, 1920, height, 1280, 720, pass != 0, pass == 2, fast));
            __asm__ volatile("sfence" ::: "memory");
            assert(!std::memcmp(dst, expected, sizeof(dst)));
        }
    }
}

static void checkDelta() {
    using rn_scanout::ScanoutDelta;
    constexpr size_t bytes = 512 * 4 + 64;
    alignas(64) uint8_t dst[3][bytes + 64], src[bytes + 1], storage[ScanoutDelta::storageBytes(bytes) + 1];
    std::memset(dst, 0xa5, sizeof(dst));
    std::memset(src, 0x27, sizeof(src));
    std::memset(storage, 0xff, sizeof(storage));
    const size_t need = ScanoutDelta::storageBytes(bytes);
    assert(need == bytes + 33 && !ScanoutDelta::storageBytes(bytes - 1));
    assert(!ScanoutDelta::storageBytes(0) && !ScanoutDelta::storageBytes(SIZE_MAX));
    assert(!ScanoutDelta::storageBytes(16u << 20));
    assert(ScanoutDelta::storageBytes(2560 * 1440 * 4) > 2560 * 1440 * 4);
    assert(!ScanoutDelta::storageBytes(3840 * 2160 * 4));
    ScanoutDelta delta;
    rn_dcn_scanout::CpuScanoutSlot slot {1, 7, 4096, bytes};
    size_t skipped = 0;
    auto update = [&](unsigned s, size_t expected) {
        slot.slot = s;
        slot.phys = 4096 * s;
        assert(delta.copy(dst[s - 1], src + 1, bytes, slot, storage, need, skipped));
        __asm__ volatile("sfence" ::: "memory");
        assert(skipped == expected);
        assert(!std::memcmp(dst[s - 1], src + 1, bytes));
        for (size_t i = bytes; i < bytes + 64; ++i) assert(dst[s - 1][i] == 0xa5);
        assert(storage[need] == 0xff);
    };
    update(1, 0);
    assert(delta.mayRepeat() && delta.identical(src + 1,bytes));
    update(3, 0);
    assert(delta.mayRepeat() && delta.identical(src + 1,bytes));
    assert(!delta.identical(src + 1,bytes - 64) && !delta.identical(nullptr,bytes));
    src[bytes] ^= 1;
    rn_scanout::DeltaWork match;
    assert(!delta.identical(src + 1,bytes,&match)); // last byte, outside any hint
    assert(match.compared == bytes + 64 && !delta.mayRepeat());
    assert(!delta.identical(src + 1,bytes,&match) && match.compared == bytes + 64);
    src[bytes] ^= 1;
    update(1, bytes);
    assert(delta.mayRepeat());
    update(2, 0);
    src[512] ^= 1; // last byte of the first block
    src[bytes] ^= 2;
    update(3, bytes - 128);
    assert(!delta.mayRepeat()); // dirty line moved, avoid a speculative extra scan
    update(2, bytes - 128);
    assert(delta.mayRepeat() && delta.identical(src + 1,bytes));
    src[bytes] ^= 0x80;
    match = {};
    assert(!delta.identical(src + 1,bytes,&match));
    assert(match.compared == 64 && delta.mayRepeat()); // cheap rejection, keep checking
    src[bytes] ^= 0x80;
    update(3, bytes);
    src[513] ^= 4;
    update(1, bytes - 192);
    update(2, bytes - 64);
    // Two interior lines change in separate frames. The second slot still
    // needs both updates when the next clean frame is presented there.
    src[65] ^= 7;
    update(1, bytes - 64);
    src[385] ^= 9;
    update(3, bytes - 192);
    update(2, bytes - 128);
    update(1, bytes - 64);
    // Changes at both ends deliberately replace the whole 512-byte group.
    src[1] ^= 1;
    src[512] ^= 1;
    update(3, bytes - 512);
    update(1, bytes - 512);
    update(1, bytes);
    ++slot.gen;
    std::memset(dst[1], 0, bytes);
    update(2, 0);
    update(2, bytes);
    delta.invalidate();
    assert(!delta.identical(src + 1,bytes));
    update(2, 0);
    slot.phys += 64;
    assert(delta.copy(dst[1], src + 1, bytes, slot, storage, need, skipped) && !skipped);
    __asm__ volatile("sfence" ::: "memory");
    assert(!delta.copy(dst[1], src, bytes, slot, storage, need - 1, skipped));
    assert(!delta.copy(dst[1] + 4, src, bytes, slot, storage, need, skipped));
    assert(!delta.copy(dst[1], src, bytes, slot, nullptr, need, skipped));
    slot.slot = 4;
    assert(!delta.copy(dst[1], src, bytes, slot, storage, need, skipped));
    slot.bytes = bytes - 1;
    slot.slot = 2;
    assert(!delta.copy(dst[1], src, bytes, slot, storage, need, skipped));
    assert(!std::memcmp(dst[1], src + 1, bytes));
}

static void checkDenseRecovery() {
    constexpr size_t bytes = 32768;
    alignas(64) uint8_t dst[3][bytes] {}, src[bytes] {}, storage[rn_scanout::ScanoutDelta::storageBytes(bytes)];
    rn_scanout::ScanoutDelta delta;
    size_t skipped = 0;
    bool bypassed = false;
    uint32_t random = 0x76543210;
    for (unsigned frame = 0; frame < 300; ++frame) {
        random = random * 1664525u + 1013904223u;
        const unsigned i = random % 3;
        rn_dcn_scanout::CpuScanoutSlot slot {i + 1, 1, 65536 * (i + 1), bytes};
        if (frame < 8) std::memset(src, frame, bytes);
        else if (frame < 260) src[random % bytes] ^= 0x81;
        if (!delta.copy(dst[i], src, bytes, slot, storage, sizeof(storage), skipped)) {
            bypassed = true;
            assert(skipped == 0 && rn_scanout::copyPackedRows(dst[i], bytes, src, bytes, bytes, 1));
        }
        __asm__ volatile("sfence" ::: "memory");
        assert(!std::memcmp(dst[i], src, bytes));
    }
    assert(bypassed && skipped == bytes);
}

static void checkRotatingEdits() {
    using rn_scanout::ScanoutDelta;
    constexpr size_t pitch = 7680, bytes = pitch * 1080;
    constexpr size_t base = ScanoutDelta::storageBytes(bytes);
    constexpr size_t capacity = base + 3 * 256 * (64 + sizeof(uint32_t));
    static_assert(capacity <= (16u << 20));
    static_assert(ScanoutDelta::preferredStorage(bytes) == capacity);
    static_assert(!ScanoutDelta::preferredStorage(SIZE_MAX));
    alignas(64) static uint8_t out[3][bytes], source[bytes + 1], storage[capacity + 2];
    uint8_t *const src = source + 1;
    storage[0] = storage[capacity + 1] = 0x73;
    ScanoutDelta delta;
    rn_scanout::DeltaWork work;
    unsigned generation = 1;
    auto step = [&](unsigned slot, size_t limit, uint64_t remap = 0) {
        rn_dcn_scanout::CpuScanoutSlot dst {slot, generation, slot * bytes + remap, bytes};
        size_t skipped;
        if (!delta.copy<true>(out[slot - 1], src, bytes, dst, storage + 1, limit, skipped, &work)) {
            assert(!skipped);
            assert(rn_scanout::copyPackedRows(out[slot - 1], pitch, src, pitch, pitch, 1080));
        }
        __asm__ volatile("sfence" ::: "memory");
        assert(!std::memcmp(out[slot - 1], src, bytes));
        assert(storage[0] == 0x73 && storage[capacity + 1] == 0x73);
        return bytes - skipped;
    };
    auto patch = [&](unsigned value) {
        for (unsigned y = 508; y < 572; ++y)
            std::memset(src + pitch * y + 928 * 4, value, 64 * 4);
    };
    for (unsigned f = 0; f < 18; ++f) {
        patch(1 + f % 3);
        const auto written = step(1 + f % 3, capacity);
        if (f >= 9) assert(!written); // same pixels already in this exact slot
    }
    patch(1);
    src[571 * pitch + 992 * 4 - 1] ^= 0x80; // one bit at the end of the last saved line
    assert(step(1, capacity) == 64);
    patch(2);
    assert(step(2, base) == 64 * 64 * 4); // basic storage remains a safe fallback
    patch(3);
    step(3, capacity);
    for (unsigned f = 0; f < 9; ++f) {
        patch(8 + f);
        assert(step(1 + f % 3, capacity) == 64 * 64 * 4);
        assert(work.shadow == 64 * 64 * 4 + 64); // no recurrence, only one extra line
    }
    for (unsigned f = 0; f < 60; ++f) {
        // Reorder edits, exceed the sparse limit, then overwrite whole groups.
        // No previous record may survive a bulk write to that slot.
        if (f % 7 == 0) std::memset(src + 508 * pitch, f, 70 * pitch);
        if (f % 9 == 0) std::memset(src, f, bytes);
        patch(1 + f % 3);
        if (f % 5) src[64 + 512 * (f % 100)] ^= 0x85;
        step(1 + (f * 7 + f / 4) % 3, f % 13 ? capacity : base);
    }
    ++generation;
    std::memset(out[0], 0xbc, bytes);
    assert(step(1, capacity) == bytes);
    std::memset(out[0], 0x35, bytes);
    assert(step(1, capacity, 4096) == bytes);
    delta.invalidate();
    std::memset(out[2], 0x56, bytes);
    assert(step(3, capacity) == bytes);

    // Four stationary two-pixel separators covered all 32 samples when
    // they were equally spaced through this packed 1080p image.
    delta.invalidate();
    for (unsigned f = 0; f < 5; ++f) {
        std::memset(src, f, bytes);
        for (unsigned y = 0; y < 1080; ++y)
            for (unsigned x = 240; x < 1920; x += 480)
                std::memset(src + pitch * y + 4 * x, 0x91, 8);
        assert(step(1 + f % 3, capacity) == bytes);
        if (f) assert(work.sampled == 256 && !work.compared && !work.shadow);
    }
    assert(step(3,capacity) == bytes && work.shadow == bytes); // rebuild after motion stops
    assert(step(3,capacity) == 0);
}
#endif

int main() {
    alignas(64) uint8_t out[5 * 192], expected[sizeof(out)], source[5 * 151];
    for (size_t i = 0; i < sizeof(source); ++i) source[i] = static_cast<uint8_t>(i * 73 + i / 67);
    std::memset(out, 0xa5, sizeof(out));
    std::memcpy(expected, out, sizeof(out));
#if defined(__x86_64__)
    checkConversion();
    checkScaling();
    checkPadded720p();
    checkDelta();
    checkDenseRecovery();
    checkRotatingEdits();
    // Odd source pitch and crop, two WC lines per row, one untouched line of padding.
    assert(rn_scanout::copyPackedRows(out, 192, source + 3, 151, 128, 5));
    __asm__ volatile("sfence" ::: "memory");
    for (size_t y = 0; y < 5; ++y) std::memcpy(expected + y * 192, source + 3 + y * 151, 128);
#endif
    assert(!rn_scanout::copyPackedRows(out + 4, 192, source, 151, 128, 5));
    assert(!rn_scanout::copyPackedRows(out, 192, source, 151, 132, 5));
    assert(!rn_scanout::copyPackedRows(out, 192, source, 60, 128, 5));
    assert(!rn_scanout::copyPackedRows(nullptr, 192, source, 151, 128, 5));
    assert(!rn_scanout::copyPackedRows(out, 192, nullptr, 151, 128, 5));
    assert(!rn_scanout::copyPackedRows(out, 192, source, SIZE_MAX, 128, 2));
    assert(!rn_scanout::copyPackedRows(out, SIZE_MAX - 63, source, 151, 128, 2));
    assert(!std::memcmp(expected, out, sizeof(out)));
}
