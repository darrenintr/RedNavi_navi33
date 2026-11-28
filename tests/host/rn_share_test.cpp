// SPDX-License-Identifier: BSD-3-Clause
// The token mixer of the cross-connection share selectors, without a GPU.
#include "rn_share.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <set>
#include <utility>

using rn_share::Mixer;
using rn_share::Token;

namespace {

void draws() {
    Mixer m;
    std::set<std::pair<uint64_t, uint64_t>> seen;
    for (uint32_t i = 0; i < 10000; i++) {
        Token t = m.next();
        assert(!(t.lo == 0 && t.hi == 0));           // next() never returns {0,0}
        assert(seen.insert({t.lo, t.hi}).second);    // every draw distinct
    }
}

void stirChanges() {
    Mixer a, b;
    a.stir(0x1122334455667788ull);
    b.stir(0x1122334455667789ull);
    bool differ = false;
    for (uint32_t i = 0; i < 16; i++) {
        Token ta = a.next(), tb = b.next();
        if (ta.lo != tb.lo || ta.hi != tb.hi) differ = true;
    }
    assert(differ);
    // And a mixer that was never stirred draws the same stream twice.
    Mixer c, d;
    for (uint32_t i = 0; i < 16; i++) {
        Token tc = c.next(), td = d.next();
        assert(tc.lo == td.lo && tc.hi == td.hi);
    }
}

} // namespace

int main() {
    draws();
    stirChanges();
    std::puts("rn_share_test: ok");
    return 0;
}
