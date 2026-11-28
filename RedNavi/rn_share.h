// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The token that names a shared object across connections (RN_UC_BO_EXPORT /
// RN_UC_BO_IMPORT and the RN_UC_SYNCOBJ_* share selectors) and the mixer the
// probe stirs to make one. Pure logic, host-tested
// (tests/host/rn_share_test.cpp).
//
// The kext links no random source, so this is NOT a cryptographic generator:
// it makes a token another process cannot enumerate, which is stronger than
// the IOSurface-id keyed sharing that already exists.
#ifndef REDNAVI_RN_SHARE_H
#define REDNAVI_RN_SHARE_H

#include <stdint.h>

namespace rn_share {

// The 128-bit name of one shared object, the same layout as rn_uc_share_token.
struct Token { uint64_t lo, hi; };

// splitmix64-style mixing of a 64-bit value.
inline uint64_t mix(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// The probe's mixer: stirred with whatever entropy is at hand at export time
// (the clock, the addresses of the kernel objects, a counter) so that the
// stream of tokens is not a fixed sequence a second process could predict.
// next() never returns {0,0}, the "no token" value.
struct Mixer {
    uint64_t s[2] = {0x243F6A8885A308D3ull, 0x452821E638D01377ull};

    void stir(uint64_t v) {
        s[0] += v + 0x9E3779B97F4A7C15ull;
        s[1] = mix(s[1] ^ s[0]);
    }

    Token next() {
        s[0] += 0x9E3779B97F4A7C15ull;
        const uint64_t z = mix(s[0] ^ s[1]);
        s[1] = mix(s[1] + z);
        Token t {z, mix(z ^ s[1])};
        if (!t.lo && !t.hi) t.hi = 1;
        return t;
    }
};

} // namespace rn_share
#endif
