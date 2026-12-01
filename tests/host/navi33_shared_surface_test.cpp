// SPDX-License-Identifier: BSD-3-Clause
// Host unit tests for cross-process GPU-to-GPU IOSurface VRAM registry.
#include "navi33_shared_surface.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnested-anon-types"
#include "rn_uapi.h"
#pragma clang diagnostic pop
#include <cassert>
#include <cstdio>

namespace s = rn_navi33::shared_surface;

int main() {
    // Verify synthetic host-import token alignment and decoding.
    const uint64_t tok = rn_shared_surface_token(0x12345678u, 1u);
    assert((tok & RN_SHARED_SURFACE_HOST_TAG) != 0);
    assert((tok & 4095ull) == 0);
    assert(((tok >> 12) & 0xffffffffu) == 0x12345678u);
    assert(((tok >> 44) & 0xffu) == 1u);

    s::Table t{};
    int nextBo = 10;
    int freedCount = 0;
    int lastFreed = -1;
    auto allocBo = [&](uint32_t) -> int { return nextBo++; };
    auto freeBo = [&](int bo) { freedCount++; lastFreed = bo; };

    uint32_t boBytes = 0;
    uint64_t gen = 99;
    // Reserve 1080p BGRA (8,294,400 bytes -> page-aligned 8,294,400).
    assert(t.reserve(310, 0, 80, 1920, 1080, 8294400u, allocBo, freeBo, &boBytes, &gen));
    assert(boBytes == 8294400u && gen == 0 && t.count == 1);
    // Before publish, consumer query must miss.
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));

    // Producer publishes seed 7 -> generation 1.
    assert(t.publish(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));
    assert(gen == 1);
    // Consumer query with matching seed 7 hits; import returns BO 10.
    assert(t.query(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));
    assert(boBytes == 8294400u && gen == 1);
    assert(t.lookupBoForImport(310, 0, 8294400u) == 10);

    // If a CPU writer mutates the IOSurface (seed becomes 8 without GPU publish),
    // consumer query must automatically miss so CPU/DMA fallback takes over.
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 8u, &boBytes, &gen));

    t.nextGeneration = UINT64_MAX - 1;
    assert(t.publish(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));
    assert(gen == UINT64_MAX);
    assert(!t.publish(310, 0, 80, 1920, 1080, 8294400u, 8u, &boBytes, &gen));
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 8u, &boBytes, &gen));

    // Resize on the same IOSurface ID drops the old BO and resets published state.
    assert(t.reserve(310, 0, 80, 1280, 720, 3686400u, allocBo, freeBo, &boBytes, &gen));
    assert(freedCount == 1 && lastFreed == 10 && boBytes == 3686400u && gen == 0);
    assert(!t.query(310, 0, 80, 1280, 720, 3686400u, 8u, &boBytes, &gen));

    // LRU capacity eviction when > kCapacity surfaces are reserved.
    for (uint32_t i = 1; i <= s::kCapacity + 2; i++) {
        assert(t.reserve(1000u + i, 0, 80, 64, 64, 16384u, allocBo, freeBo, &boBytes, &gen));
    }
    assert(t.count == s::kCapacity && t.evictions >= 3);

    std::puts("Navi33 shared GPU IOSurface registry tests passed");
    return 0;
}
