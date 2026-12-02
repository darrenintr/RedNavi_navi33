// SPDX-License-Identifier: BSD-3-Clause
// Host unit tests for cross-process GPU-to-GPU IOSurface VRAM registry.
#include "navi33_shared_surface.h"
#include "navi33_bo_lifetime.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnested-anon-types"
#include "rn_uapi.h"
#pragma clang diagnostic pop
#include <cassert>
#include <cstdio>

namespace s = rn_navi33::shared_surface;

constexpr uint32_t kOwnerA = 11u;
constexpr uint32_t kOwnerB = 22u;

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
    assert(t.reserve(310, 0, 80, 1920, 1080, 8294400u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
    assert(boBytes == 8294400u && gen == 0 && t.count == 1);
    // Before publish, consumer query must miss.
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));

    // Producer publishes seed 7 -> generation 1.
    assert(t.publish(310, 0, 80, 1920, 1080, 8294400u, 7u, kOwnerA, &boBytes, &gen));
    assert(gen == 1);
    // Consumer query with matching seed 7 hits; import returns BO 10.
    assert(t.query(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));
    assert(boBytes == 8294400u && gen == 1);
    assert(t.lookupBoForImport(310, 0, 8294400u, kOwnerB) == 10);

    // If a CPU writer mutates the IOSurface (seed becomes 8 without GPU publish),
    // consumer query must automatically miss so CPU/DMA fallback takes over.
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 8u, &boBytes, &gen));

    t.nextGeneration = UINT64_MAX - 1;
    assert(t.publish(310, 0, 80, 1920, 1080, 8294400u, 7u, kOwnerA, &boBytes, &gen));
    assert(gen == UINT64_MAX);
    assert(!t.publish(310, 0, 80, 1920, 1080, 8294400u, 8u, kOwnerA, &boBytes, &gen));
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));
    assert(!t.query(310, 0, 80, 1920, 1080, 8294400u, 8u, &boBytes, &gen));

    // Resize on the same IOSurface ID drops the old BO and resets published state.
    assert(t.reserve(310, 0, 80, 1280, 720, 3686400u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
    assert(freedCount == 1 && lastFreed == 10 && boBytes == 3686400u && gen == 0);
    assert(!t.query(310, 0, 80, 1280, 720, 3686400u, 8u, &boBytes, &gen));

    // LRU capacity eviction when > kCapacity surfaces are reserved.
    for (uint32_t i = 1; i <= s::kCapacity + 2; i++) {
        assert(t.reserve(1000u + i, 0, 80, 64, 64, 16384u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
    }
    assert(t.count == s::kCapacity && t.evictions >= 3);

    // Shared backing lifetime: creation is the first reference, imports add
    // references, and eviction/close each drops exactly one. The backing is
    // released only when the last reference drops; reference overflow is refused.
    {
        uint32_t refs = 0;
        assert(rn_bo_drop_ref(&refs));                  // creator closes, no importers
        refs = 0;
        assert(rn_bo_add_ref(&refs) && refs == 1);       // first import
        assert(!rn_bo_drop_ref(&refs) && refs == 0);     // registry eviction: importer remains
        assert(rn_bo_drop_ref(&refs));                   // importer closes: final release
        refs = 0;
        assert(rn_bo_add_ref(&refs) && rn_bo_add_ref(&refs) && refs == 2);
        assert(!rn_bo_drop_ref(&refs) && !rn_bo_drop_ref(&refs) && refs == 0);
        assert(rn_bo_drop_ref(&refs));
        refs = UINT32_MAX;
        assert(!rn_bo_add_ref(&refs) && refs == UINT32_MAX);
    }

    // Cross-client ownership: the reserving connection may import backing it
    // has not published yet, but another connection may neither import that
    // unpublished backing nor publish/reshape the reservation. Publication is
    // what hands read access to other clients; failed foreign mutations leave
    // the published seed and generation intact.
    {
        s::Table owned{};
        int ownedBo = 900;
        auto ownedAlloc = [&](uint32_t) -> int { return ownedBo++; };
        auto ownedFree = [&](int) {};
        assert(!owned.reserve(500, 0, 80, 64, 64, 16384u, 0u, ownedAlloc, ownedFree, &boBytes, &gen));
        assert(owned.reserve(500, 0, 80, 64, 64, 16384u, kOwnerA, ownedAlloc, ownedFree, &boBytes, &gen));
        assert(owned.lookupBoForImport(500, 0, 16384u, kOwnerA) == 900);
        assert(owned.lookupBoForImport(500, 0, 16384u, kOwnerB) < 0);
        assert(owned.lookupBoForImport(500, 0, 16384u, 0u) < 0);
        assert(!owned.publish(500, 0, 80, 64, 64, 16384u, 40u, kOwnerB, &boBytes, &gen));
        assert(!owned.reserve(500, 0, 80, 64, 64, 16384u, kOwnerB, ownedAlloc, ownedFree, &boBytes, &gen));
        assert(!owned.publish(500, 0, 80, 64, 64, 16384u, 40u, 0u, &boBytes, &gen));
        assert(owned.publish(500, 0, 80, 64, 64, 16384u, 40u, kOwnerA, &boBytes, &gen) && gen == 1);
        assert(owned.lookupBoForImport(500, 0, 16384u, kOwnerB) == 900);
        assert(!owned.reserve(500, 0, 81, 64, 64, 16384u, kOwnerB, ownedAlloc, ownedFree, &boBytes, &gen));
        assert(owned.query(500, 0, 80, 64, 64, 16384u, 40u, &boBytes, &gen) && gen == 1);
    }

    // Invalid shapes are refused without allocating or changing the table.
    {
        s::Table invalid{};
        const uint32_t beforeMisses = invalid.misses;
        assert(!invalid.reserve(0, 0, 80, 64, 64, 16384u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
        assert(!invalid.reserve(1, 8, 80, 64, 64, 16384u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
        assert(!invalid.reserve(1, 0, 80, 0, 64, 16384u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
        assert(!invalid.reserve(1, 0, 80, 64, 0, 16384u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
        assert(!invalid.reserve(1, 0, 80, 64, 64, 0, kOwnerA, allocBo, freeBo, &boBytes, &gen));
        assert(!invalid.reserve(1, 0, 80, 64, 64, s::kMaxSingleBytes + 4096u, kOwnerA, allocBo, freeBo, &boBytes, &gen));
        assert(invalid.count == 0 && invalid.vramBytes == 0 && invalid.misses == beforeMisses);
    }

    // Payload bytes are page-aligned at reservation; a same-size metadata change
    // unpublishes the entry, and republishing advances the generation instead of
    // reusing the serial of the previous content.
    {
        s::Table meta{};
        int metaBo = 300;
        auto metaAlloc = [&](uint32_t) -> int { return metaBo++; };
        auto metaFree = [&](int) {};
        assert(meta.reserve(77, 0, 80, 64, 64, 1u, kOwnerA, metaAlloc, metaFree, &boBytes, &gen));
        assert(boBytes == 4096u && gen == 0);
        assert(meta.publish(77, 0, 80, 64, 64, 1u, 10u, kOwnerA, &boBytes, &gen) && gen == 1);
        assert(meta.reserve(77, 0, 81, 64, 64, 1u, kOwnerA, metaAlloc, metaFree, &boBytes, &gen));
        assert(boBytes == 4096u && gen == 0);       // the backing is reusable, its content authority is not
        assert(!meta.query(77, 0, 81, 64, 64, 1u, 10u, &boBytes, &gen));
        assert(meta.publish(77, 0, 81, 64, 64, 1u, 10u, kOwnerA, &boBytes, &gen) && gen == 2);
        assert(meta.query(77, 0, 81, 64, 64, 1u, 10u, &boBytes, &gen) && gen == 2);
    }

    // IOSurfaceID recycling: once the registry drops the old backing, a later
    // surface with the same ID and shape receives a fresh BO and starts
    // unpublished at generation zero. Neither the old seed nor the old serial can match it.
    {
        s::Table recycle{};
        int recycleBo = 400;
        int recycledFreed = -1;
        auto recycleAlloc = [&](uint32_t) -> int { return recycleBo++; };
        auto recycleFree = [&](int bo) { recycledFreed = bo; };
        assert(recycle.reserve(900, 0, 80, 64, 64, 16384u, kOwnerA, recycleAlloc, recycleFree, &boBytes, &gen));
        assert(recycle.publish(900, 0, 80, 64, 64, 16384u, 33u, kOwnerA, &boBytes, &gen) && gen == 1);
        const int slot = recycle.findSlot(900, 0);
        assert(slot >= 0);
        const int oldBo = recycle.dropSlot(slot);
        assert(oldBo == 400);
        recycleFree(oldBo);
        assert(recycledFreed == 400 && recycle.count == 0 && recycle.vramBytes == 0);
        assert(recycle.reserve(900, 0, 80, 64, 64, 16384u, kOwnerA, recycleAlloc, recycleFree, &boBytes, &gen));
        assert(gen == 0);
        assert(!recycle.query(900, 0, 80, 64, 64, 16384u, 33u, &boBytes, &gen));
        assert(recycle.publish(900, 0, 80, 64, 64, 16384u, 34u, kOwnerA, &boBytes, &gen) && gen == 2);
        assert(recycle.lookupBoForImport(900, 0, boBytes, kOwnerB) == 401);
    }

    // Allocation failure evicts the least-recently-used backing and retries.
    // If allocation still fails after every eviction, reservation fails cleanly
    // with an empty table rather than keeping a partially initialized entry.
    {
        s::Table pressure{};
        int pressureBo = 500;
        int failures = 0;
        int freed[8] = {};
        unsigned freedCount = 0;
        auto pressureAlloc = [&](uint32_t) -> int {
            if (failures) { failures--; return -1; }
            return pressureBo++;
        };
        auto pressureFree = [&](int bo) { assert(freedCount < 8); freed[freedCount++] = bo; };
        assert(pressure.reserve(601, 0, 80, 64, 64, 16384u, kOwnerA, pressureAlloc, pressureFree, &boBytes, &gen));
        assert(pressure.reserve(602, 0, 80, 64, 64, 16384u, kOwnerA, pressureAlloc, pressureFree, &boBytes, &gen));
        failures = 1;
        assert(pressure.reserve(603, 0, 80, 64, 64, 16384u, kOwnerA, pressureAlloc, pressureFree, &boBytes, &gen));
        assert(freedCount == 1 && freed[0] == 500);   // 601 was the oldest entry
        assert(pressure.findSlot(601, 0) < 0 && pressure.findSlot(602, 0) >= 0 && pressure.findSlot(603, 0) >= 0);
        failures = 8;
        assert(!pressure.reserve(604, 0, 80, 64, 64, 16384u, kOwnerA, pressureAlloc, pressureFree, &boBytes, &gen));
        assert(pressure.count == 0 && pressure.vramBytes == 0 && pressure.findSlot(604, 0) < 0);
    }

    // The aggregate VRAM budget is a hard boundary: a reservation crossing it
    // evicts enough old backing to return exactly to the budget.
    {
        s::Table budget{};
        int budgetBo = 700;
        int budgetFreed = 0;
        auto budgetAlloc = [&](uint32_t) -> int { return budgetBo++; };
        auto budgetFree = [&](int) { budgetFreed++; };
        for (uint32_t i = 0; i < 4; i++)
            assert(budget.reserve(800 + i, 0, 80, 64, 64, s::kMaxSingleBytes, kOwnerA, budgetAlloc, budgetFree, &boBytes, &gen));
        assert(budget.count == 4 && budget.vramBytes == s::kMaxTotalVramBytes);
        assert(budget.reserve(805, 0, 80, 64, 64, s::kMaxSingleBytes, kOwnerA, budgetAlloc, budgetFree, &boBytes, &gen));
        assert(budget.count == 4 && budget.vramBytes == s::kMaxTotalVramBytes);
        assert(budgetFreed == 1 && budget.evictions == 1 && budget.findSlot(800, 0) < 0);
    }

    std::puts("Navi33 shared GPU IOSurface registry tests passed");
    return 0;
}
