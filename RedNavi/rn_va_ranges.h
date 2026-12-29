// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Half-open byte ranges [va, va+size) of a connection's GPU address space and
// the arithmetic of RN_UC_VA_MAP's REPLACE/CLEAR flags: what a range removes
// from a mapping and what stays on each side. IB lookup uses the same ranges.
// Host tests cover cuts in rn_va_ranges_test and hints in rn_submission_lookup_test.
#ifndef REDNAVI_RN_VA_RANGES_H
#define REDNAVI_RN_VA_RANGES_H

#include <stdint.h>

namespace rn_va {

struct Range { uint64_t va, size; };

// One set per IB position keeps the preamble and payload from evicting
// each other. Remember indices only. After a wait even a previously valid
// slot can be empty, split, replaced by PRT or reused for another mapping.
class IbMapHints {
    static constexpr uint32_t capacity = 4;
    uint32_t slots[capacity] {};
    uint32_t count {0};

    template <typename Map>
    static bool covers(const Map &m, Range ib) {
        return m.used && !m.prt && ib.va >= m.va && ib.size <= m.size &&
               ib.va - m.va <= m.size - ib.size;
    }
    void remember(uint32_t slot, uint32_t pos) {
        for (; pos; --pos) slots[pos] = slots[pos - 1];
        slots[0] = slot;
    }
public:
    template <typename Maps>
    bool contains(const Maps &maps, uint32_t limit, Range ib) {
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t slot = slots[i];
            if (slot >= limit || !covers(maps[slot], ib)) continue;
            if (i) remember(slot, i);
            return true;
        }
        for (uint32_t i = 0; i < limit; ++i) {
            if (!covers(maps[i], ib)) continue;
            if (count < capacity) ++count;
            remember(i, count - 1);
            return true;
        }
        return false;
    }
};

// What of `mapping` the range `r` removes: the overlap itself, and the head
// (before) and tail (after) parts of the mapping that stay. `overlaps` is
// false when the two share no byte; touching ranges, where one ends exactly
// where the other begins, overlap in nothing.
struct Cut {
    bool overlaps;
    Range overlap;
    bool head;
    Range headPart;
    bool tail;
    Range tailPart;
};

constexpr uint64_t end(Range r) { return r.va + r.size; }

// Splits `mapping` against `r`: `overlap` is what `r` takes away, `headPart`
// what stays before it and `tailPart` what stays after it. A mapping fully
// covered by `r` has neither head nor tail; an `r` strictly inside a mapping
// leaves both.
constexpr Cut cut(Range mapping, Range r) {
    Cut c {};
    const uint64_t mEnd = end(mapping);
    const uint64_t rEnd = end(r);
    const uint64_t lo = mapping.va > r.va ? mapping.va : r.va;
    const uint64_t hi = mEnd < rEnd ? mEnd : rEnd;
    if (lo >= hi) return c;
    c.overlaps = true;
    c.overlap = {lo, hi - lo};
    if (lo > mapping.va) { c.head = true; c.headPart = {mapping.va, lo - mapping.va}; }
    if (hi < mEnd) { c.tail = true; c.tailPart = {hi, mEnd - hi}; }
    return c;
}

} // namespace rn_va
#endif
