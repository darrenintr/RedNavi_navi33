// SPDX-License-Identifier: BSD-3-Clause
// The interval arithmetic of RN_UC_VA_MAP's REPLACE/CLEAR flags, without a GPU.
#include "rn_va_ranges.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

using rn_va::Cut;
using rn_va::Range;
using rn_va::cut;

namespace {

void disjoint() {
    // R sits after the mapping: nothing shared.
    Cut c = cut({0x1000, 0x1000}, {0x3000, 0x1000});
    assert(!c.overlaps && !c.head && !c.tail);
    // R sits before the mapping.
    c = cut({0x3000, 0x1000}, {0x1000, 0x1000});
    assert(!c.overlaps && !c.head && !c.tail);
}

void touching() {
    // One ends where the other begins: no shared byte, so no overlap.
    Cut c = cut({0x1000, 0x1000}, {0x2000, 0x1000});
    assert(!c.overlaps && !c.head && !c.tail);
    c = cut({0x2000, 0x1000}, {0x1000, 0x1000});
    assert(!c.overlaps && !c.head && !c.tail);
    // An empty range overlaps nothing either.
    c = cut({0x1000, 0x1000}, {0x1800, 0});
    assert(!c.overlaps);
}

void identical() {
    Cut c = cut({0x1000, 0x2000}, {0x1000, 0x2000});
    assert(c.overlaps);
    assert(c.overlap.va == 0x1000 && c.overlap.size == 0x2000);
    assert(!c.head && !c.tail);
}

void inside() {
    // R strictly inside the mapping: head and tail both stay.
    Cut c = cut({0x1000, 0x4000}, {0x2000, 0x1000});
    assert(c.overlaps);
    assert(c.overlap.va == 0x2000 && c.overlap.size == 0x1000);
    assert(c.head && c.headPart.va == 0x1000 && c.headPart.size == 0x1000);
    assert(c.tail && c.tailPart.va == 0x3000 && c.tailPart.size == 0x2000);
}

void covers() {
    // R covers the whole mapping and then some.
    Cut c = cut({0x2000, 0x1000}, {0x1000, 0x4000});
    assert(c.overlaps);
    assert(c.overlap.va == 0x2000 && c.overlap.size == 0x1000);
    assert(!c.head && !c.tail);
    // R covers the mapping exactly at the edges.
    c = cut({0x2000, 0x1000}, {0x2000, 0x1000});
    assert(c.overlaps && !c.head && !c.tail);
}

void headOnly() {
    // R cuts the head of the mapping: only the tail stays.
    Cut c = cut({0x2000, 0x3000}, {0x1000, 0x2000});
    assert(c.overlaps);
    assert(c.overlap.va == 0x2000 && c.overlap.size == 0x1000);
    assert(!c.head);
    assert(c.tail && c.tailPart.va == 0x3000 && c.tailPart.size == 0x2000);
}

void tailOnly() {
    // R cuts the tail of the mapping: only the head stays.
    Cut c = cut({0x1000, 0x3000}, {0x3000, 0x2000});
    assert(c.overlaps);
    assert(c.overlap.va == 0x3000 && c.overlap.size == 0x1000);
    assert(c.head && c.headPart.va == 0x1000 && c.headPart.size == 0x2000);
    assert(!c.tail);
}

void onePage() {
    Cut c = cut({0x1000, 0x1000}, {0x1000, 0x1000});
    assert(c.overlaps && !c.head && !c.tail);
    c = cut({0x1000, 0x1000}, {0x1000, 0x2000});
    assert(c.overlaps && !c.head && !c.tail);
    c = cut({0x1000, 0x2000}, {0x1000, 0x1000});
    assert(c.overlaps);
    assert(c.head == false && c.tail && c.tailPart.va == 0x2000 && c.tailPart.size == 0x1000);
}

void nearTop() {
    // Ranges just under the 48-bit hole: the arithmetic must not wrap.
    const uint64_t top = (1ull << 47) - 0x2000;
    Cut c = cut({top, 0x2000}, {top + 0x1000, 0x1000});
    assert(c.overlaps);
    assert(c.head && c.headPart.va == top && c.headPart.size == 0x1000);
    assert(!c.tail);
    c = cut({top, 0x2000}, {top, 0x4000});
    assert(c.overlaps && !c.head && !c.tail);
    // The last byte of the lower half against the first byte past it.
    c = cut({(1ull << 47) - 0x1000, 0x1000}, {1ull << 47, 0x1000});
    assert(!c.overlaps);
}

} // namespace

int main() {
    disjoint();
    touching();
    identical();
    inside();
    covers();
    headOnly();
    tailOnly();
    onePage();
    nearTop();
    std::puts("rn_va_ranges_test: ok");
    return 0;
}
