// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "scanout_rows.h"
#include "../RedNavi/rn_dcn_scanout.h"

namespace rn_scanout {

// Logical byte counts for host replay. memcmp can stop early, so compared
// counts the requested spans once, not bytes fetched by a memory controller.
struct DeltaWork {
    size_t sampled = 0, compared = 0, shadow = 0;
};

// A single packed host image plus a byte per 64-byte line. A set bit means
// that slot contains exactly these bytes, even when flips are superseded or the
// scheduler skips a slot. Never read the WC destination or trust a seed/hash.
// The caller serializes copies and fences once before publishing the slot.
class ScanoutDelta {
    static constexpr size_t kLine = 64;
    static constexpr size_t kBlock = 8 * kLine;
    static constexpr size_t kBudget = 16u << 20;
    static constexpr unsigned kSlots = rn_dcn_scanout::Queue::kMaxSlots;
    static_assert(kSlots <= 8, "one bit per slot");
    uint32_t generation = 0;
    uint64_t physical[kSlots] {};
    uint8_t *image = nullptr;
    size_t length = 0;
    static constexpr unsigned kSamples = 32;
    uint64_t samples[kSamples] {};
    bool sampled = false;
    bool valid = false;
    bool tryRepeat = false;
    size_t lastChange = 0;

    // The latest image alone forgets a small recurring edit when another
    // slot displays a different version of it. Retain up to 16 KiB of exact
    // line contents per slot, plus their offsets, in the same allocation.
    // Entry j only matches candidate j of the next update of this slot.
    // Reordering or overflow can only cost a write, never justify a skip.
    static constexpr unsigned kHistoryLines = 256;
    static constexpr size_t kEntry = sizeof(uint32_t) + kLine;
    static constexpr size_t kHistory = kHistoryLines * kEntry;
    unsigned saved[kSlots] {};

    template<bool measure>
    static bool remember(uint8_t *entry, bool prior, uint32_t offset,
                         const uint8_t *line, DeltaWork *work) {
        uint8_t *data = entry + sizeof(offset);
        if (prior) {
            uint32_t previous;
            __builtin_memcpy(&previous, entry, sizeof(previous));
            if (previous == offset) {
                if constexpr (measure) work->compared += kLine;
                if (!__builtin_memcmp(data, line, kLine)) return true;
            }
        }
        if constexpr (measure) work->shadow += kLine;
        __builtin_memcpy(entry, &offset, sizeof(offset));
        __builtin_memcpy(data, line, kLine);
        return false;
    }

    // Samples can only select a full copy. Skipping a write always requires
    // the exact comparison below. Track even bypassed frames so a continuous
    // full-screen change never needs a periodic full shadow rebuild.
    bool dense(const uint8_t *src, size_t bytes, bool spread) {
        if (bytes < kSamples * kBlock) return false;
        unsigned changed = 0;
        const size_t span = bytes / kSamples;
        for (unsigned i = 0; i < kSamples; ++i) {
            // At 1080p, equal spacing visits just four x coordinates.
            // Permute the position within each band so narrow stationary
            // separators cannot hide motion in all 32 bands. No extra reads.
            size_t offset = i * span + span / 2;
            if (spread && bytes == 7680u * 1080u) {
                const unsigned phase = (13 * i + 7) % kSamples;
                offset = i * span + ((2 * phase + 1) * (span / (2 * kSamples)) & ~size_t(7));
            }
            uint64_t pair;
            __builtin_memcpy(&pair, src + offset, sizeof(pair));
            changed += pair != samples[i];
            samples[i] = pair;
        }
        const bool full = sampled && changed >= kSamples / 2;
        sampled = true;
        return full;
    }

    static bool differentWord(const uint8_t *a, const uint8_t *b) {
        uint64_t x, y;
        __builtin_memcpy(&x, a, sizeof(x));
        __builtin_memcpy(&y, b, sizeof(y));
        return x != y;
    }

public:
    static constexpr size_t storageBytes(size_t bytes) {
        if (!bytes || bytes > kBudget || (bytes & 63u)) return 0;
        const size_t total = bytes + bytes / kLine;
        return total <= kBudget ? total : 0;
    }

    static constexpr size_t preferredStorage(size_t bytes) {
        const size_t base = storageBytes(bytes);
        return bytes == 7680u * 1080u && base && base <= kBudget - kSlots * kHistory
            ? base + kSlots * kHistory : base;
    }

    void invalidate() { valid = sampled = false; }

    // Try even the first repeat. An edit to the previous dirty line costs
    // only a short negative check. On a miss or a change of location, wait
    // until the ordinary copy loop observes an unchanged frame again.
    bool mayRepeat() const { return valid && tryRepeat; }
    bool identical(const uint8_t *src, size_t bytes, DeltaWork *work = nullptr) {
        if (!mayRepeat() || !src || length != bytes) return false;
        if (work) work->compared += kLine;
        if (__builtin_memcmp(src + lastChange, image + lastChange, kLine)) return false;
        if (work) work->compared += bytes;
        tryRepeat = !__builtin_memcmp(src, image, bytes);
        return tryRepeat;
    }

    // Only for tightly packed, 1:1 frames in exclusively CPU-written slots.
    // False leaves dst untouched and requires the normal full copy.
    template<bool measure = false>
    bool copy(uint8_t *dst, const uint8_t *src, size_t bytes,
              const rn_dcn_scanout::CpuScanoutSlot &slot, uint8_t *storage,
              size_t capacity, size_t &skipped, DeltaWork *work = nullptr, bool spreadSamples = true) {
        skipped = 0;
        if constexpr (measure) {
            if (!work) { invalidate(); return false; }
            *work = {};
        }
#if defined(__x86_64__)
        const size_t need = storageBytes(bytes);
        if (!need || !storage || capacity < need || !dst || !src ||
            (reinterpret_cast<uintptr_t>(dst) & 63u) || slot.bytes < bytes ||
            !slot.slot || slot.slot > kSlots || !slot.phys) {
            invalidate();
            return false;
        }
        const unsigned index = slot.slot - 1;
        if (generation != slot.gen || image != storage || length != bytes ||
            (physical[index] && physical[index] != slot.phys)) {
            invalidate();
            for (auto &p : physical) p = 0;
            generation = slot.gen;
            image = storage;
            length = bytes;
        }
        physical[index] = slot.phys;
        if constexpr (measure)
            if (bytes >= kSamples * kBlock) work->sampled = sizeof(samples);
        if (dense(src, bytes, spreadSamples)) {
            valid = false;
            return false;
        }
        const uint8_t bit = static_cast<uint8_t>(1u << index);
        const uint64_t bits = 0x0101010101010101ull * bit;
        uint8_t *owners = image + bytes;
        const size_t preferred = preferredStorage(bytes);
        const bool history = preferred > need && capacity >= preferred;
        if (!valid || !history) for (auto &count : saved) count = 0;
        if (!valid) {
            lastChange = 0;
            if constexpr (measure) work->shadow += bytes;
            __builtin_memcpy(image, src, bytes);
            __builtin_memset(owners, bit, need - bytes);
            streamLines(dst, image, bytes);
            valid = tryRepeat = true;
            return true;
        }
        skipped = bytes;
        bool equal = true;
        const size_t previousChange = lastChange;
        unsigned kept = 0, limit = history ? 1 : 0;
        for (size_t off = 0; off < bytes; off += kBlock) {
            const size_t n = bytes - off < kBlock ? bytes - off : kBlock;
            uint8_t *masks = owners + off / kLine;
            const uint8_t *from = src + off;
            uint8_t *ref = image + off;
            // One comparison and one mask load cover eight clean lines.
            // The final short group only uses its individual mask bytes.
            if constexpr (measure) work->compared += n;
            const bool changed = __builtin_memcmp(from, ref, n) != 0;
            equal &= !changed;
            if (n == kBlock) {
                if (!changed) {
                    uint64_t mask;
                    __builtin_memcpy(&mask, masks, sizeof(mask));
                    if ((mask & bits) == bits) continue;
                    if (!(mask & bits)) {
                        mask |= bits;
                        __builtin_memcpy(masks, &mask, sizeof(mask));
                        streamLines(dst + off, ref, kBlock);
                        skipped -= kBlock;
                        continue;
                    }
                } else {
                    if constexpr (measure) work->compared += 8;
                    const bool first = differentWord(from, ref);
                    if constexpr (measure) if (first) work->compared += 8;
                    if (first && differentWord(from + kBlock - 8, ref + kBlock - 8)) {
                        // Both ends changed. Refresh the entire group, including
                        // any clean lines in between, without eight more compares.
                        if constexpr (measure) work->shadow += kBlock;
                        lastChange = off;
                        __builtin_memcpy(ref, from, kBlock);
                        __builtin_memcpy(masks, &bits, sizeof(bits));
                        streamLines(dst + off, ref, kBlock);
                        skipped -= kBlock;
                        continue;
                    }
                }
            }
            // A boundary or a partially populated slot. Only change the
            // snapshot for lines whose other slot proofs we revoke.
            for (unsigned i = 0; i < n; i += kLine) {
                uint8_t &mask = masks[i / kLine];
                if constexpr (measure) if (changed) work->compared += kLine;
                if (changed && __builtin_memcmp(from + i, ref + i, kLine)) {
                    if constexpr (measure) work->shadow += kLine;
                    lastChange = off + i;
                    __builtin_memcpy(ref + i, from + i, kLine);
                    mask = bit;
                } else if (mask & bit) {
                    continue;
                } else {
                    mask |= bit;
                }
                if (kept < limit) {
                    uint8_t *entry = storage + need + index * kHistory + kept * kEntry;
                    const bool prior = kept < saved[index];
                    ++kept;
                    if (remember<measure>(entry, prior, static_cast<uint32_t>(off + i), ref + i, work)) {
                        // Spend more than one line of bookkeeping only
                        // after the first edit actually recurs in this slot.
                        limit = kHistoryLines;
                        continue;
                    }
                }
                streamLines(dst + off + i, ref + i, kLine);
                skipped -= kLine;
            }
        }
        // Replace the complete list, even on a clean frame or bulk write.
        // A line overwritten by a fast 512-byte store loses its old proof.
        saved[index] = kept;
        if (equal) tryRepeat = true;
        else if (previousChange != lastChange) tryRepeat = false;
        return true;
#else
        (void)dst; (void)src; (void)bytes; (void)slot; (void)storage; (void)capacity; (void)spreadSamples;
        return false;
#endif
    }
};
}
