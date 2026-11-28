// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Half-open byte ranges [va, va+size) of a connection's GPU address space and
// the arithmetic of RN_UC_VA_MAP's REPLACE/CLEAR flags: what a range removes
// from a mapping and what of the mapping stays on each side. Pure arithmetic,
// host-tested (tests/host/rn_va_ranges_test.cpp); it never touches the card.
#ifndef REDNAVI_RN_VA_RANGES_H
#define REDNAVI_RN_VA_RANGES_H

#include <stdint.h>

namespace rn_va {

struct Range { uint64_t va, size; };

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
