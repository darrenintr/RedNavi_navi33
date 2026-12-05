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

// Hardened 256-bit ChaCha-style ARX sponge mixer for cross-connection share
// tokens. On x86_64 CPUs with RDRAND, callers also stir hardware entropy via
// stirHardwareEntropy() alongside kernel PRNG (libkern random()), monotonic
// timestamps, and object pointers, producing unpredictable 128-bit tokens
// without adding extra KPI dependencies.
// next() never returns {0,0}, the "no token" value.
struct Mixer {
    uint64_t s[4] = {
        0x243F6A8885A308D3ull, 0x452821E638D01377ull,
        0x13198A2E03707344ull, 0xA4093822299F31D0ull,
    };

    static inline uint64_t rotl64(uint64_t x, unsigned r) {
        return (x << r) | (x >> (64u - r));
    }

    void permute() {
        for (int round = 0; round < 4; ++round) {
            s[0] += s[1]; s[3] = rotl64(s[3] ^ s[0], 32);
            s[2] += s[3]; s[1] = rotl64(s[1] ^ s[2], 24);
            s[0] += s[1]; s[3] = rotl64(s[3] ^ s[0], 16);
            s[2] += s[3]; s[1] = rotl64(s[1] ^ s[2], 63);
            const uint64_t t = s[0];
            s[0] = s[1]; s[1] = s[2]; s[2] = s[3]; s[3] = t;
        }
    }

    void stir(uint64_t v) {
        s[0] ^= v;
        s[1] += v + 0x9E3779B97F4A7C15ull;
        permute();
    }

    // Mix hardware RDRAND entropy on x86_64 when supported by CPUID.
    bool stirHardwareEntropy() {
#if defined(__x86_64__)
        uint32_t eax = 1u, ebx = 0u, ecx = 0u, edx = 0u;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
        if (ecx & (1u << 30)) { // CPUID.01H:ECX.RDRAND[bit 30]
            bool got = false;
            for (int w = 0; w < 2; ++w) {
                uint64_t val = 0;
                unsigned char ok = 0;
                for (int tries = 0; tries < 10 && !ok; ++tries) {
                    __asm__ volatile("rdrand %0; setc %1" : "=r"(val), "=qm"(ok));
                }
                if (ok) { stir(val); got = true; }
            }
            return got;
        }
#endif
        return false;
    }

    Token next() {
        s[0] += 0x9E3779B97F4A7C15ull;
        s[2] ^= 0xBF58476D1CE4E5B9ull;
        permute();
        Token t {mix(s[0] ^ s[2]), mix(s[1] ^ s[3])};
        if (!t.lo && !t.hi) t.hi = 1;
        return t;
    }
};

} // namespace rn_share
#endif
