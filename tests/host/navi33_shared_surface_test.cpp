// SPDX-License-Identifier: BSD-3-Clause
// Host unit tests for cross-process GPU-to-GPU IOSurface VRAM registry.
#include "navi33_shared_surface.h"
#include "navi33_bo_lifetime.h"
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnested-anon-types"
#endif
#include "rn_uapi.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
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
        const uint32_t maxFit = static_cast<uint32_t>(s::kMaxTotalVramBytes / s::kMaxSingleBytes);
        for (uint32_t i = 0; i < maxFit; i++)
            assert(budget.reserve(800 + i, 0, 80, 64, 64, s::kMaxSingleBytes, kOwnerA, budgetAlloc, budgetFree, &boBytes, &gen));
        assert(budget.count == maxFit && budget.vramBytes == s::kMaxTotalVramBytes);
        assert(budget.reserve(800 + maxFit, 0, 80, 64, 64, s::kMaxSingleBytes, kOwnerA, budgetAlloc, budgetFree, &boBytes, &gen));
        assert(budget.count == maxFit && budget.vramBytes == s::kMaxTotalVramBytes);
        assert(budgetFreed == 1 && budget.evictions == 1 && budget.findSlot(800, 0) < 0);
    }

    // -------------------------------------------------------------------------
    // Hardened v2 backing-proof and per-connection grant security tests
    // -------------------------------------------------------------------------
    static_assert(s::kGrantTag == RN_SHARED_SURFACE_GRANT_TAG, "Grant tag must match UAPI");

    auto makeProof = [](uint64_t backingBytes, uint64_t physBase) {
        s::BackingProof p{};
        uint64_t offsets[s::kMaxBackingSamples]{};
        const uint32_t n = s::selectSampleOffsets(backingBytes, offsets);
        p.backingBytes = backingBytes;
        p.sampleCount = n;
        for (uint32_t i = 0; i < n; i++) p.physPages[i] = physBase + offsets[i];
        return p;
    };

    // Sample offset selection: strictly ascending, 4K aligned, in-bounds across all sizes.
    {
        uint64_t offsets[s::kMaxBackingSamples]{};
        assert(s::selectSampleOffsets(0, offsets) == 0);
        assert(s::selectSampleOffsets(123, offsets) == 0);
        assert(s::selectSampleOffsets(s::kMaxBackingBytes + 4096ull, offsets) == 0);
        const uint64_t pageCounts[] = {1, 2, 4, 8, 9, 10, 16, 100, 2025, 8192, 65536};
        for (uint64_t pages : pageCounts) {
            const uint64_t bytes = pages << 12;
            const uint32_t n = s::selectSampleOffsets(bytes, offsets);
            const uint32_t want = pages < s::kMaxBackingSamples
                ? static_cast<uint32_t>(pages) : s::kMaxBackingSamples;
            assert(n == want);
            assert(offsets[0] == 0);
            assert(offsets[n - 1] == ((pages - 1) << 12));
            for (uint32_t i = 0; i < n; i++) {
                assert((offsets[i] & 4095ull) == 0 && offsets[i] < bytes);
                if (i > 0) assert(offsets[i] > offsets[i - 1]);
            }
        }
    }

    // BackingProof validation: reject empty, unaligned, wrong count, and vm_remap aliased pages.
    {
        s::BackingProof good = makeProof(65536ull, 0x100000000ull);
        assert(good.valid());
        s::BackingProof badZero = good;
        badZero.physPages[3] = 0;
        assert(!badZero.valid());
        s::BackingProof badAlign = good;
        badAlign.physPages[2] |= 0x100ull;
        assert(!badAlign.valid());
        s::BackingProof badAlias = good;
        badAlias.physPages[4] = badAlias.physPages[0]; // vm_remap duplicate physical page spoof
        assert(!badAlias.valid());
        s::BackingProof badCount = good;
        badCount.sampleCount = 4;
        assert(!badCount.valid());
    }

    // Forged numeric ID, unauthorized attacker, non-admin authorized consumer,
    // publish-before-GPU-done prevention, ID recycling, and owner close teardown.
    {
        constexpr uint32_t kChrome = 101u;
        constexpr uint32_t kWindowServer = 202u;
        constexpr uint32_t kAttacker = 303u;
        s::Table vt{};
        int vBo = 1000;
        int vFreedCount = 0;
        int vLastFreed = -1;
        auto vAlloc = [&](uint32_t) -> int { return vBo++; };
        auto vFree = [&](int bo) { vFreedCount++; vLastFreed = bo; };

        const s::BackingProof proofChrome = makeProof(8294400ull, 0x200000000ull);
        const s::BackingProof proofAttacker = makeProof(8294400ull, 0x300000000ull);
        const s::BackingProof proofSmall = makeProof(4096ull, 0x400000000ull);
        s::VerifiedResult vr{};

        // Backing smaller than payload must be refused.
        assert(!vt.reserveVerified(310, 0, 80, 1920, 1080, 8294400u, kChrome, proofSmall, vAlloc, vFree, &vr));
        assert(vt.count == 0);

        // Non-admin Chrome reserves (310, 0, proofChrome).
        assert(vt.reserveVerified(310, 0, 80, 1920, 1080, 8294400u, kChrome, proofChrome, vAlloc, vFree, &vr));
        assert(vr.boBytes == 8294400u && vr.generation == 0 && vr.boIdx == 1000 && vr.entrySerial == 1 && !vr.consumerObserved);
        const uint64_t chromeSerial = vr.entrySerial;

        // Before GPU publish, even authorized WindowServer (holding proofChrome) must miss and cannot import.
        assert(!vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kWindowServer) < 0);
        // Owner Chrome MAY import its own unpublished backing to copy GPU pixels into it.
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kChrome) == 1000);

        // Attacker with guessed ID 310 + different backing CANNOT publish Chrome's slot.
        assert(!vt.publishVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kAttacker, proofAttacker, &vr));
        // Even an authorized consumer holding proofChrome CANNOT publish Chrome's slot.
        assert(!vt.publishVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));

        // Chrome publishes after GPU completion at seed 7.
        assert(vt.publishVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kChrome, proofChrome, &vr));
        assert(vr.generation == 1 && vr.entrySerial == chromeSerial && !vr.consumerObserved);

        // Adversarial forged ID: Attacker knows ID 310, shape, and seed 7, but holds proofAttacker -> MUST MISS!
        assert(!vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kAttacker, proofAttacker, &vr));
        // Legacy v1 path is strictly isolated from v2 verified entries.
        assert(vt.findSlot(310, 0) < 0);
        assert(!vt.query(310, 0, 80, 1920, 1080, 8294400u, 7u, &boBytes, &gen));
        assert(vt.lookupBoForImport(310, 0, 8294400u, kAttacker) < 0);

        // Authorized WindowServer (holding live IOSurface -> proofChrome) queries seed 7 -> HITS & marks consumerObserved!
        assert(vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));
        assert(vr.generation == 1 && vr.boIdx == 1000 && vr.entrySerial == chromeSerial && vr.consumerObserved);
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kWindowServer) == 1000);

        // Seed mismatch (CPU mutated surface to seed 8) -> automatic miss!
        assert(!vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 8u, kWindowServer, proofChrome, &vr));
        // Companion sRGB view format (81 = BGRA8Unorm_sRGB) matches BGRA8Unorm (80);
        // incompatible format (70 = RGBA8Unorm) or dimension mismatch -> automatic miss!
        assert(vt.queryVerified(310, 0, 81, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));
        assert(!vt.queryVerified(310, 0, 70, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));
        assert(!vt.queryVerified(310, 0, 80, 1920, 1079, 8294400u, 7u, kWindowServer, proofChrome, &vr));

        // Double-buffered mid-frame isolation: when Chrome re-reserves Frame 2 on the
        // SAME surface with identical shape, the slot lazily allocates staging BO 1001
        // while keeping published Frame 1 (BO 1000, seed 7, gen 1) live for consumers.
        assert(vt.reserveVerified(310, 0, 80, 1920, 1080, 8294400u, kChrome, proofChrome, vAlloc, vFree, &vr));
        assert(vr.boIdx == 1001 && vr.entrySerial == chromeSerial && vr.generation == 0 && vr.consumerObserved);
        assert(vt.vramBytes == 2ull * 8294400ull);
        // While Frame 2 GPU work is in flight in staging BO 1001:
        // - WindowServer querying seed 7 STILL HITS Frame 1 (BO 1000, zero stale host-RAM fallback!).
        // - WindowServer CANNOT import in-flight staging BO 1001, while Chrome CAN import BO 1001.
        assert(vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));
        assert(vr.boIdx == 1000 && vr.generation == 1);
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kWindowServer, 1000) == 1000);
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kWindowServer, 1001) < 0);
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kChrome, 1001) == 1001);

        // Once Frame 2 GPU work retires and Chrome pre-publishes seed 8, BO 1001 swaps to live (gen 2)
        // while BO 1000 stays queryable at prevSeed 7 (gen 1) for zero-gap seed-bump handoff!
        assert(vt.publishVerified(310, 0, 80, 1920, 1080, 8294400u, 8u, kChrome, proofChrome, &vr));
        assert(vr.generation == 2 && vr.boIdx == 1001 && vr.consumerObserved);
        assert(vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));
        assert(vr.generation == 1 && vr.boIdx == 1000);
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kWindowServer, 1000) == 1000);
        assert(vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 8u, kWindowServer, proofChrome, &vr));
        assert(vr.generation == 2 && vr.boIdx == 1001);
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kWindowServer, 1001) == 1001);
        // Any other seed (e.g. CPU mutated surface to seed 9) still misses immediately.
        assert(!vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 9u, kWindowServer, proofChrome, &vr));

        // Frame 3 ping-pongs back to BO 1000 with zero new BO allocations, clears prevSeed 7,
        // and keeps Frame 2 (BO 1001, seed 8) live until publish!
        assert(vt.reserveVerified(310, 0, 80, 1920, 1080, 8294400u, kChrome, proofChrome, vAlloc, vFree, &vr));
        assert(vr.boIdx == 1000 && vBo == 1002 && vr.consumerObserved);
        assert(!vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 7u, kWindowServer, proofChrome, &vr));
        assert(vt.lookupBoBySerial(chromeSerial, 310, 0, 8294400u, kWindowServer, 1000) < 0);
        assert(vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 8u, kWindowServer, proofChrome, &vr));
        assert(vr.boIdx == 1001 && vr.generation == 2);
        assert(vt.publishVerified(310, 0, 80, 1920, 1080, 8294400u, 9u, kChrome, proofChrome, &vr));
        assert(vr.boIdx == 1000 && vr.generation == 3);

        // IOSurfaceID recycling & anti-squatting: another process gets recycled ID 310 with
        // new backing proofAttacker; Chrome's live slot (310, 0, proofChrome) stays untouched,
        // and each slot matches only its own backing proof.
        assert(vt.reserveVerified(310, 0, 80, 1920, 1080, 8294400u, kAttacker, proofAttacker, vAlloc, vFree, &vr));
        assert(vr.boIdx == 1002 && vr.entrySerial == 2 && vt.count == 2);
        assert(vt.publishVerified(310, 0, 80, 1920, 1080, 8294400u, 9u, kAttacker, proofAttacker, &vr));
        assert(vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 9u, kWindowServer, proofChrome, &vr));
        assert(vr.boIdx == 1000 && vr.entrySerial == chromeSerial);
        assert(vt.queryVerified(310, 0, 80, 1920, 1080, 8294400u, 9u, kWindowServer, proofAttacker, &vr));
        assert(vr.boIdx == 1002 && vr.entrySerial == 2);

        // Consumer close resets consumerObserved without dropping producer's slot.
        assert(vt.releaseOwner(kWindowServer, vFree) == 0);
        assert(vt.count == 2);
        assert(vt.reserveVerified(310, 0, 80, 1920, 1080, 8294400u, kChrome, proofChrome, vAlloc, vFree, &vr));
        assert(!vr.consumerObserved);

        // Producer close drops Chrome's slot and frees BOTH primary and staging BOs without touching other owners.
        assert(vt.releaseOwner(kChrome, vFree) == 1);
        assert(vFreedCount == 2 && vt.count == 1 && vt.vramBytes == 8294400ull);
        assert(vt.findSlotVerified(310, 0, proofChrome) < 0);
        assert(vt.findSlotVerified(310, 0, proofAttacker) >= 0);
    }

    // Per-owner quota isolation & eviction priority: unpublished/unobserved slots are evicted
    // before published consumer-observed slots, and one noisy client never evicts another owner.
    {
        s::Table quota{};
        int qBo = 2000;
        auto qAlloc = [&](uint32_t) -> int { return qBo++; };
        auto qFree = [&](int) {};
        const s::BackingProof victimProof = makeProof(16384ull, 0x500000000ull);
        const s::BackingProof hotProof = makeProof(16384ull, 0x580000000ull);
        s::VerifiedResult vr{};
        assert(quota.reserveVerified(700, 0, 80, 64, 64, 16384u, kOwnerA, victimProof, qAlloc, qFree, &vr));
        assert(quota.publishVerified(700, 0, 80, 64, 64, 16384u, 1u, kOwnerA, victimProof, &vr));
        // OwnerB's oldest slot is published AND consumerObserved -> must survive OwnerB's own flood
        // while newer unpublished slots are evicted first.
        assert(quota.reserveVerified(701, 0, 80, 64, 64, 16384u, kOwnerB, hotProof, qAlloc, qFree, &vr));
        assert(quota.publishVerified(701, 0, 80, 64, 64, 16384u, 5u, kOwnerB, hotProof, &vr));
        assert(quota.queryVerified(701, 0, 80, 64, 64, 16384u, 5u, kOwnerA, hotProof, &vr));
        assert(vr.consumerObserved);
        for (uint32_t i = 0; i < s::kMaxSlotsPerOwner + 10u; i++) {
            const s::BackingProof p = makeProof(16384ull, 0x600000000ull + static_cast<uint64_t>(i) * 0x10000ull);
            assert(quota.reserveVerified(9000u + i, 0, 80, 64, 64, 16384u, kOwnerB, p, qAlloc, qFree, &vr));
        }
        assert(quota.count == 1u + s::kMaxSlotsPerOwner);
        assert(quota.findSlotVerified(700, 0, victimProof) >= 0); // OwnerA survived OwnerB's flood
        assert(quota.findSlotVerified(701, 0, hotProof) >= 0);    // Consumer-observed slot survived unpublished flood
    }

    // Per-connection GrantTable security: stable 2-slot ping-pong reuse, serial-change invalidation,
    // cross-client isolation, and revocation.
    {
        s::GrantTable grantsA{};
        s::GrantTable grantsE{};
        uint64_t nonce = 0x1000u;
        auto nextNonce = [&]() { return ++nonce; };

        assert(!s::GrantTable::isGrantToken(rn_shared_surface_token(310u, 0u))); // legacy v1 token is NOT a v2 grant token
        assert(!s::GrantTable::isGrantToken(0x100000000ull));                    // user VA is NOT a grant token

        const uint64_t tok1 = grantsA.grant(1u, 310u, 0u, 16384u, 42, nextNonce);
        assert(s::GrantTable::isGrantToken(tok1));
        assert((tok1 & RN_SHARED_SURFACE_HOST_TAG) != 0 && (tok1 & 4095ull) == 0);
        // Same (entrySerial, boIdx, boBytes) reuses the exact token for Vulkan handle caching.
        assert(grantsA.grant(1u, 310u, 0u, 16384u, 42, nextNonce) == tok1);
        // Double-buffered ping-pong on the SAME entrySerial (BO 43) retains BOTH tok1 and tok1b simultaneously!
        const uint64_t tok1b = grantsA.grant(1u, 310u, 0u, 16384u, 43, nextNonce);
        assert(s::GrantTable::isGrantToken(tok1b) && tok1b != tok1);
        assert(grantsA.grant(1u, 310u, 0u, 16384u, 42, nextNonce) == tok1);
        assert(grantsA.grant(1u, 310u, 0u, 16384u, 43, nextNonce) == tok1b);
        const s::Grant *g = grantsA.lookup(tok1, 16384u);
        assert(g && g->entrySerial == 1u && g->boIdx == 42);
        const s::Grant *gb = grantsA.lookup(tok1b, 16384u);
        assert(gb && gb->entrySerial == 1u && gb->boIdx == 43);
        // Wrong size rejected.
        assert(grantsA.lookup(tok1, 32768u) == nullptr);
        // Stolen token presented on Attacker's connection -> MUST BE REFUSED!
        assert(grantsE.lookup(tok1, 16384u) == nullptr);
        // Reallocation (new entrySerial 2) issues a distinct token and revokes BOTH stale grants for (310, 0).
        const uint64_t tok2 = grantsA.grant(2u, 310u, 0u, 16384u, 44, nextNonce);
        assert(s::GrantTable::isGrantToken(tok2) && tok2 != tok1 && tok2 != tok1b);
        assert(grantsA.lookup(tok1, 16384u) == nullptr);
        assert(grantsA.lookup(tok1b, 16384u) == nullptr);
        assert(grantsA.lookup(tok2, 16384u) != nullptr);
        // Revocation (e.g. after BO quarantine/eviction) removes the grant immediately.
        grantsA.revokeByToken(tok2);
        assert(grantsA.lookup(tok2, 16384u) == nullptr);
    }

    // Demand-driven consumer-interest reservation: internal app tiles never queried by
    // another process do not allocate VRAM BOs or evict live window surfaces; once a
    // distinct consumer queries the surface, Frame 2 reserves immediately.
    {
        s::Table demand{};
        int dBo = 3000;
        int dAllocs = 0;
        auto dAlloc = [&](uint32_t) -> int { dAllocs++; return dBo++; };
        auto dFree = [&](int) {};
        const s::BackingProof tileProof = makeProof(65536ull, 0x700000000ull);
        const s::BackingProof winProof = makeProof(8294400ull, 0x800000000ull);
        s::VerifiedResult vr{};

        // Producer tries to reserve an internal tile with requireConsumerInterest=true -> skipped!
        assert(!demand.reserveVerified(1100, 0, 80, 128, 128, 65536u, kOwnerA, tileProof, dAlloc, dFree, &vr, true));
        assert(demand.count == 0 && dAllocs == 0 && demand.skippedNoInterest == 1u);
        // Producer querying its own surface does NOT count as cross-process consumer interest.
        assert(!demand.queryVerified(1100, 0, 80, 128, 128, 65536u, 1u, kOwnerA, tileProof, &vr));
        assert(!demand.reserveVerified(1100, 0, 80, 128, 128, 65536u, kOwnerA, tileProof, dAlloc, dFree, &vr, true));
        assert(demand.count == 0 && dAllocs == 0 && demand.skippedNoInterest == 2u);

        // Distinct consumer (WindowServer = kOwnerB) queries winProof -> misses Frame 1, records interest!
        assert(!demand.queryVerified(1101, 0, 80, 1920, 1080, 8294400u, 1u, kOwnerB, winProof, &vr));
        // Frame 2: producer now reserves winProof successfully!
        assert(demand.reserveVerified(1101, 0, 80, 1920, 1080, 8294400u, kOwnerA, winProof, dAlloc, dFree, &vr, true));
        assert(demand.count == 1 && dAllocs == 1 && vr.boIdx == 3000 && !vr.consumerObserved);
        // Before consumer hits QUERY, re-reserving stays single-buffered (no wasted staging BO).
        assert(demand.publishVerified(1101, 0, 80, 1920, 1080, 8294400u, 2u, kOwnerA, winProof, &vr));
        assert(demand.reserveVerified(1101, 0, 80, 1920, 1080, 8294400u, kOwnerA, winProof, dAlloc, dFree, &vr, true));
        assert(dAllocs == 1 && vr.boIdx == 3000);
        assert(demand.publishVerified(1101, 0, 80, 1920, 1080, 8294400u, 3u, kOwnerA, winProof, &vr));
        // Consumer hits QUERY -> consumerObserved becomes true -> next reserve double-buffers!
        assert(demand.queryVerified(1101, 0, 80, 1920, 1080, 8294400u, 3u, kOwnerB, winProof, &vr));
        assert(vr.consumerObserved);
        assert(demand.reserveVerified(1101, 0, 80, 1920, 1080, 8294400u, kOwnerA, winProof, dAlloc, dFree, &vr, true));
        assert(dAllocs == 2 && vr.boIdx == 3001);
        // Consumer close clears its interest entries so stale interest does not linger.
        assert(demand.releaseOwner(kOwnerB, dFree) == 0);
        assert(!demand.hasConsumerInterest(1101, 0, winProof, kOwnerA));
    }

    // Two-sided pre-check handshake (producerSeen / hasEntryOrProducer / hasEntryOrInterest)
    // and staleness eviction demotion: CPU-only surfaces fast-miss without touching interest[],
    // while stale idle consumer-observed slots demote to tier 0 after kStaleClockDelta ops.
    {
        s::Table hs{};
        int hBo = 4000;
        auto hAlloc = [&](uint32_t) -> int { return hBo++; };
        auto hFree = [&](int) {};
        const s::BackingProof cpuProof = makeProof(65536ull, 0x900000000ull);
        const s::BackingProof gpuProof = makeProof(65536ull, 0x910000000ull);
        s::VerifiedResult vr{};

        // CPU-only surface 2000 was never probed by a Metal producer -> fast QUERY miss.
        assert(!hs.hasEntryOrProducer(2000, 0));
        assert(!hs.hasEntryOrInterest(2000, 0, kOwnerA));

        // Metal producer probes surface 2001 on Frame 1 -> skipped, records producerSeen.
        assert(!hs.hasEntryOrInterest(2001, 0, kOwnerA));
        assert(!hs.reserveVerified(2001, 0, 80, 128, 128, 65536u, kOwnerA, gpuProof, hAlloc, hFree, &vr, true));
        assert(hs.hasEntryOrProducer(2001, 0));
        assert(!hs.hasEntryOrProducer(2000, 0)); // CPU surface still fast-misses!

        // Consumer (WindowServer) now passes pre-check for 2001 -> records verified interest.
        assert(!hs.queryVerified(2001, 0, 80, 128, 128, 65536u, 1u, kOwnerB, gpuProof, &vr));
        assert(hs.hasEntryOrInterest(2001, 0, kOwnerA));
        assert(!hs.hasEntryOrInterest(2001, 0, kOwnerB)); // self-interest does not count

        // Producer Frame 2 passes pre-check and promotes to VRAM.
        assert(hs.reserveVerified(2001, 0, 80, 128, 128, 65536u, kOwnerA, gpuProof, hAlloc, hFree, &vr, true));
        assert(hs.publishVerified(2001, 0, 80, 128, 128, 65536u, 2u, kOwnerA, gpuProof, &vr));
        assert(hs.queryVerified(2001, 0, 80, 128, 128, 65536u, 2u, kOwnerB, gpuProof, &vr));
        assert(vr.consumerObserved);

        // Fresh consumer-observed slot is tier 3; after advancing clock past kStaleClockDelta
        // it demotes to tier 2 (still strictly above tier 0 unpublished / stale host-mirrored
        // and tier 1 fresh host-mirrored slots) so live GPU-only windows never fall back to
        // stale host RAM unless the pool is genuinely exhausted.
        const int slot2001 = hs.findSlotVerified(2001, 0, gpuProof);
        assert(slot2001 >= 0);
        assert(hs.evictionTier(hs.entries[slot2001]) == 3u);
        hs.clock += s::kStaleClockDelta + 1u;
        assert(hs.evictionTier(hs.entries[slot2001]) == 2u);

        // Producer teardown clears producerSeen as well as entries.
        assert(hs.releaseOwner(kOwnerA, hFree) == 1);
        assert(!hs.hasEntryOrProducer(2001, 0));
        (void)cpuProof;
    }

    // Dynamic VRAM budget derivation and automatic time-based idle reclamation:
    // staging BO shrinks at kIdleStagingTtlNs, unpublished entries reap at kIdleUnpublishedTtlNs,
    // and idle published entries reap at kIdlePublishedTtlNs, returning VRAM usage to 0.
    {
        s::Table dyn{};
        dyn.configureBudget(8ull << 30); // 8 GiB -> 35% = ~2867 MiB (within [512 MiB, 3584 MiB])
        assert(dyn.maxTotalVramBytes >= s::kMinDynamicTotalVramBytes &&
               dyn.maxTotalVramBytes <= s::kMaxDynamicTotalVramBytes);
        assert(dyn.maxVramBytesPerOwner == (((dyn.maxTotalVramBytes * 3ull) / 4ull) & ~4095ull));
        dyn.configureBudget(512ull << 20); // small card clamps to floor
        assert(dyn.maxTotalVramBytes == s::kMinDynamicTotalVramBytes);
        dyn.configureBudget(24ull << 30); // huge card clamps to ceiling
        assert(dyn.maxTotalVramBytes == s::kMaxDynamicTotalVramBytes);

        int dBo = 5000;
        int dFreed = 0;
        auto dAlloc = [&](uint32_t) -> int { return dBo++; };
        auto dFree = [&](int) { dFreed++; };
        const s::BackingProof p1 = makeProof(65536ull, 0xa00000000ull);
        const s::BackingProof p2 = makeProof(65536ull, 0xa10000000ull);
        const s::BackingProof p3 = makeProof(65536ull, 0xa20000000ull);
        s::VerifiedResult vr{};
        const uint64_t t0 = 100000000000ull;

        // VRAM-authoritative double-buffered slot (surface 3001) + unpublished slot (surface 3002)
        // + host-mirrored published slot (surface 3003, no consumer writeback skip).
        assert(dyn.reserveVerified(3001, 0, 80, 128, 128, 65536u, kOwnerA, p1, dAlloc, dFree, &vr, false, t0));
        assert(dyn.publishVerified(3001, 0, 80, 128, 128, 65536u, 1u, kOwnerA, p1, &vr, t0));
        assert(dyn.queryVerified(3001, 0, 80, 128, 128, 65536u, 1u, kOwnerB, p1, &vr, t0));
        // Second reserve creates double-buffer staging BO with consumerObserved=true; publish marks vramAuthoritative.
        assert(dyn.reserveVerified(3001, 0, 80, 128, 128, 65536u, kOwnerA, p1, dAlloc, dFree, &vr, false, t0));
        assert(dyn.publishVerified(3001, 0, 80, 128, 128, 65536u, 2u, kOwnerA, p1, &vr, t0));
        assert(dyn.reserveVerified(3002, 0, 80, 128, 128, 65536u, kOwnerA, p2, dAlloc, dFree, &vr, false, t0));
        assert(dyn.reserveVerified(3003, 0, 80, 128, 128, 65536u, kOwnerA, p3, dAlloc, dFree, &vr, false, t0));
        assert(dyn.publishVerified(3003, 0, 80, 128, 128, 65536u, 1u, kOwnerA, p3, &vr, t0));
        assert(dyn.count == 3u && dyn.vramBytes == 65536ull * 4ull);

        // At t0 + 4s: extra staging BO of 3001 shrinks back to pool; primary 3001, 3002, and 3003 stay alive.
        assert(dyn.reapIdle(t0 + s::kIdleStagingTtlNs, dFree) == 1u);
        assert(dFreed == 1 && dyn.count == 3u && dyn.vramBytes == 65536ull * 3ull);
        assert(dyn.queryVerified(3001, 0, 80, 128, 128, 65536u, 2u, kOwnerB, p1, &vr, t0)); // primary still hits!

        // At t0 + 5s: unpublished slot 3002 is reaped; published 3001 and 3003 stay alive.
        assert(dyn.reapIdle(t0 + s::kIdleUnpublishedTtlNs, dFree) == 1u);
        assert(dFreed == 2 && dyn.count == 2u && dyn.vramBytes == 65536ull * 2ull);
        assert(dyn.findSlotVerified(3002, 0, p2) < 0);

        // At t0 + 15s: host-mirrored published slot 3003 is reaped, while VRAM-authoritative
        // slot 3001 MUST survive so static on-screen UI (e.g., menu bar clock) never falls back
        // to stale CPU RAM after 15s idle — even across 60s+ or after consumer disconnect.
        assert(dyn.reapIdle(t0 + s::kIdlePublishedTtlNs, dFree) == 1u);
        assert(dFreed == 3 && dyn.count == 1u && dyn.vramBytes == 65536ull && dyn.reaped == 3u);
        assert(dyn.findSlotVerified(3003, 0, p3) < 0);
        assert(dyn.reapIdle(t0 + 60000000000ull, dFree) == 0u);
        assert(dyn.queryVerified(3001, 0, 80, 128, 128, 65536u, 2u, kOwnerB, p1, &vr, t0));
        // Even if consumer disconnects (clearing consumerObserved), vramAuthoritative still protects 3001.
        assert(dyn.releaseOwner(kOwnerB, dFree) == 0u);
        assert(dyn.reapIdle(t0 + 90000000000ull, dFree) == 0u);
        assert(dyn.count == 1u && dyn.vramBytes == 65536ull);
        // Producer teardown reclaims the remaining authoritative BO cleanly.
        assert(dyn.releaseOwner(kOwnerA, dFree) == 1u && dFreed == 4 && dyn.count == 0u && dyn.vramBytes == 0ull);
    }

    // Bi-planar NV12 (Plane 0 R8Unorm + Plane 1 RG8Unorm) 3-frame VCN4 <-> WindowServer
    // demand-only handshake with shared BackingProof and zero-gap double-buffered seed bump.
    {
        s::Table vid{};
        int nextVidBo = 7000;
        int vidFreed = 0;
        auto vAlloc = [&](uint32_t) -> int { return nextVidBo++; };
        auto vFree = [&](int) { vidFreed++; };
        const uint32_t kSurf = 4201u;
        const uint32_t kYBytes = 1920u * 1080u;
        const uint32_t kUvBytes = 960u * 540u * 2u;
        const s::BackingProof ioProof = makeProof(3133440ull, 0xb00000000ull);
        s::VerifiedResult yRes{}, uvRes{};

        // Frame 1 (demand-only): VCN4 probes RESERVE -> skippedNoInterest, records producerSeen.
        assert(!vid.reserveVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, kOwnerA, ioProof, vAlloc, vFree, &yRes, true));
        assert(!vid.reserveVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, kOwnerA, ioProof, vAlloc, vFree, &uvRes, true));
        assert(vid.hasEntryOrProducer(kSurf, 0u) && vid.hasEntryOrProducer(kSurf, 1u));
        // WindowServer queries Frame 1 (seed=1) -> misses, records interest for both planes.
        assert(!vid.queryVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, 1u, kOwnerB, ioProof, &yRes));
        assert(!vid.queryVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, 1u, kOwnerB, ioProof, &uvRes));

        // Frame 2 (mirror): VCN4 reserves both planes -> succeeds (consumerObserved still false),
        // mirrors to host+VRAM, bumps seed to 2, publishes both planes at seed=2.
        assert(vid.reserveVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, kOwnerA, ioProof, vAlloc, vFree, &yRes, true));
        assert(vid.reserveVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, kOwnerA, ioProof, vAlloc, vFree, &uvRes, true));
        assert(!yRes.consumerObserved && !uvRes.consumerObserved);
        assert(vid.publishVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, 2u, kOwnerA, ioProof, &yRes));
        assert(vid.publishVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, 2u, kOwnerA, ioProof, &uvRes));
        // WindowServer queries Frame 2 (seed=2) -> HIT on both planes, sets consumerObserved=true!
        assert(vid.queryVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, 2u, kOwnerB, ioProof, &yRes));
        assert(vid.queryVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, 2u, kOwnerB, ioProof, &uvRes));
        assert(yRes.consumerObserved && uvRes.consumerObserved);
        const int yBo2 = yRes.boIdx, uvBo2 = uvRes.boIdx;

        // Frame 3 (VRAM-only): VCN4 re-reserves -> gets double-buffered staging BOs with consumerObserved=true,
        // pre-publishes at seed=3 while seed=2 stays queryable via prevSeed!
        assert(vid.reserveVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, kOwnerA, ioProof, vAlloc, vFree, &yRes, true));
        assert(vid.reserveVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, kOwnerA, ioProof, vAlloc, vFree, &uvRes, true));
        assert(yRes.consumerObserved && uvRes.consumerObserved);
        assert(yRes.boIdx != yBo2 && uvRes.boIdx != uvBo2);
        const int yBo3 = yRes.boIdx, uvBo3 = uvRes.boIdx;
        assert(vid.publishVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, 3u, kOwnerA, ioProof, &yRes));
        assert(vid.publishVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, 3u, kOwnerA, ioProof, &uvRes));
        // Zero-gap handoff: consumer querying seed=2 OR seed=3 both hit their exact plane BOs.
        assert(vid.queryVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, 2u, kOwnerB, ioProof, &yRes) && yRes.boIdx == yBo2);
        assert(vid.queryVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, 2u, kOwnerB, ioProof, &uvRes) && uvRes.boIdx == uvBo2);
        assert(vid.queryVerified(kSurf, 0u, 10u, 1920u, 1080u, kYBytes, 3u, kOwnerB, ioProof, &yRes) && yRes.boIdx == yBo3);
        assert(vid.queryVerified(kSurf, 1u, 30u, 960u, 540u, kUvBytes, 3u, kOwnerB, ioProof, &uvRes) && uvRes.boIdx == uvBo3);
        // Clean teardown frees all 4 BOs (2 planes x 2 double-buffer slots).
        assert(vid.releaseOwner(kOwnerA, vFree) == 2u && vidFreed == 4 && vid.count == 0u && vid.vramBytes == 0ull);
    }

    // Companion UNORM <-> sRGB format compatibility (BGRA8 80<->81, RGBA8 70<->71):
    // QuartzCore CA::CG::fill_image and WindowServer often wrap the same IOSurface with
    // the companion linear/sRGB MTLPixelFormat; query/publish/re-reserve must match instead
    // of missing and falling back to stale host CPU RAM.
    {
        s::Table fmtTbl{};
        int nextFmtBo = 8000;
        int fmtFreed = 0;
        auto fAlloc = [&](uint32_t) -> int { return nextFmtBo++; };
        auto fFree = [&](int) { fmtFreed++; };
        const s::BackingProof pfBgra = makeProof(65536ull, 0xc00000000ull);
        const s::BackingProof pfRgba = makeProof(65536ull, 0xc10000000ull);
        s::VerifiedResult vr{};

        assert(fmtTbl.reserveVerified(5001u, 0u, 80u, 128u, 128u, 65536u, kOwnerA, pfBgra, fAlloc, fFree, &vr));
        assert(fmtTbl.publishVerified(5001u, 0u, 80u, 128u, 128u, 65536u, 1u, kOwnerA, pfBgra, &vr));
        // Consumer querying BGRA8Unorm_sRGB (81) hits BGRA8Unorm (80) entry; incompatible formats still miss.
        assert(fmtTbl.queryVerified(5001u, 0u, 81u, 128u, 128u, 65536u, 1u, kOwnerB, pfBgra, &vr));
        assert(vr.consumerObserved);
        assert(!fmtTbl.queryVerified(5001u, 0u, 70u, 128u, 128u, 65536u, 1u, kOwnerB, pfBgra, &vr));
        assert(!fmtTbl.queryVerified(5001u, 0u, 94u, 128u, 128u, 65536u, 1u, kOwnerB, pfBgra, &vr));
        // Producer re-reserving/publishing with companion sRGB (81) preserves double-buffering and consumerObserved.
        const int bo1 = vr.boIdx;
        assert(fmtTbl.reserveVerified(5001u, 0u, 81u, 128u, 128u, 65536u, kOwnerA, pfBgra, fAlloc, fFree, &vr));
        assert(vr.consumerObserved && vr.boIdx != bo1);
        assert(fmtTbl.publishVerified(5001u, 0u, 81u, 128u, 128u, 65536u, 2u, kOwnerA, pfBgra, &vr));
        assert(fmtTbl.queryVerified(5001u, 0u, 80u, 128u, 128u, 65536u, 2u, kOwnerB, pfBgra, &vr));

        // RGBA8Unorm_sRGB (71) <-> RGBA8Unorm (70) companion pair.
        assert(fmtTbl.reserveVerified(5002u, 0u, 71u, 128u, 128u, 65536u, kOwnerA, pfRgba, fAlloc, fFree, &vr));
        assert(fmtTbl.publishVerified(5002u, 0u, 71u, 128u, 128u, 65536u, 1u, kOwnerA, pfRgba, &vr));
        assert(fmtTbl.queryVerified(5002u, 0u, 70u, 128u, 128u, 65536u, 1u, kOwnerB, pfRgba, &vr));
        assert(!fmtTbl.queryVerified(5002u, 0u, 80u, 128u, 128u, 65536u, 1u, kOwnerB, pfRgba, &vr));
        assert(fmtTbl.releaseOwner(kOwnerA, fFree) == 2u && fmtFreed == 3);
    }

    // Explicit per-surface release (RN_SHARED_SURF_RELEASE), grant revocation, planar video
    // eviction tier priority, and idle planar-video reaping after kIdleVideoAuthoritativeTtlNs:
    // prevents long-lived video producers (e.g. WallpaperAerialsExtension) from saturating
    // kCapacity across clip transitions while still protecting static BGRA desktop windows.
    {
        s::Table rel{};
        s::GrantTable grants{};
        int nextRelBo = 9000;
        int relFreed = 0;
        auto rAlloc = [&](uint32_t) -> int { return nextRelBo++; };
        auto rFree = [&](int) { relFreed++; };
        uint64_t nonce = 100u;
        auto nextNonce = [&]() { return ++nonce; };

        const s::BackingProof pfVid1 = makeProof(131072ull, 0xd00000000ull);
        const s::BackingProof pfVid2 = makeProof(131072ull, 0xd10000000ull);
        const s::BackingProof pfDesk = makeProof(65536ull, 0xd20000000ull);
        s::VerifiedResult vr{};
        const uint64_t t0 = 500000000000ull;

        // Owner A publishes bi-planar P010 video surface 6001 (R16Unorm=20, RG16Unorm=60)
        // and surface 6002 (NV12 R8Unorm=10, RG8Unorm=30), plus desktop BGRA surface 6003 (80).
        assert(rel.reserveVerified(6001u, 0u, 20u, 256u, 128u, 65536u, kOwnerA, pfVid1, rAlloc, rFree, &vr, false, t0));
        assert(rel.publishVerified(6001u, 0u, 20u, 256u, 128u, 65536u, 1u, kOwnerA, pfVid1, &vr, t0));
        assert(rel.queryVerified(6001u, 0u, 20u, 256u, 128u, 65536u, 1u, kOwnerB, pfVid1, &vr, t0));
        const uint64_t gTok0 = grants.grant(vr.entrySerial, 6001u, 0u, vr.boBytes, vr.boIdx, nextNonce);
        assert(gTok0 != 0 && grants.lookup(gTok0, vr.boBytes) != nullptr);

        assert(rel.reserveVerified(6001u, 1u, 60u, 128u, 64u, 32768u, kOwnerA, pfVid1, rAlloc, rFree, &vr, false, t0));
        assert(rel.publishVerified(6001u, 1u, 60u, 128u, 64u, 32768u, 1u, kOwnerA, pfVid1, &vr, t0));
        assert(rel.queryVerified(6001u, 1u, 60u, 128u, 64u, 32768u, 1u, kOwnerB, pfVid1, &vr, t0));
        const uint64_t gTok1 = grants.grant(vr.entrySerial, 6001u, 1u, vr.boBytes, vr.boIdx, nextNonce);
        assert(gTok1 != 0 && grants.lookup(gTok1, vr.boBytes) != nullptr);

        assert(rel.reserveVerified(6002u, 0u, 10u, 256u, 128u, 32768u, kOwnerA, pfVid2, rAlloc, rFree, &vr, false, t0));
        assert(rel.publishVerified(6002u, 0u, 10u, 256u, 128u, 32768u, 1u, kOwnerA, pfVid2, &vr, t0));
        assert(rel.queryVerified(6002u, 0u, 10u, 256u, 128u, 32768u, 1u, kOwnerB, pfVid2, &vr, t0));

        assert(rel.reserveVerified(6003u, 0u, 80u, 128u, 128u, 65536u, kOwnerA, pfDesk, rAlloc, rFree, &vr, false, t0));
        assert(rel.publishVerified(6003u, 0u, 80u, 128u, 128u, 65536u, 1u, kOwnerA, pfDesk, &vr, t0));
        assert(rel.queryVerified(6003u, 0u, 80u, 128u, 128u, 65536u, 1u, kOwnerB, pfDesk, &vr, t0));
        const uint64_t gTokDesk = grants.grant(vr.entrySerial, 6003u, 0u, vr.boBytes, vr.boIdx, nextNonce);
        assert(gTokDesk != 0);

        // Eviction tier: planar video VRAM-authoritative (tier 2) yields before live desktop BGRA (tier 3).
        const int sVid2 = rel.findSlotVerified(6002u, 0u, pfVid2);
        const int sDesk = rel.findSlotVerified(6003u, 0u, pfDesk);
        assert(sVid2 >= 0 && sDesk >= 0);
        assert(s::Table::isPlanarVideoEntry(rel.entries[sVid2]));
        assert(!s::Table::isPlanarVideoEntry(rel.entries[sDesk]));
        assert(rel.evictionTier(rel.entries[sVid2]) < rel.evictionTier(rel.entries[sDesk]));
        assert(rel.evictionTier(rel.entries[sDesk]) == 3u);

        // Non-owner cannot release Owner A's surface 6001.
        assert(rel.releaseSurface(6001u, kOwnerB, rFree) == 0u);
        assert(rel.count == 4u && relFreed == 0);

        // Owner A explicitly releases surface 6001 -> both planes dropped immediately; 6002 and 6003 intact.
        grants.revokeBySurface(6001u);
        assert(grants.lookup(gTok0, 65536u) == nullptr);
        assert(grants.lookup(gTok1, 32768u) == nullptr);
        assert(grants.lookup(gTokDesk, 65536u) != nullptr);
        assert(rel.releaseSurface(6001u, kOwnerA, rFree) == 2u);
        assert(relFreed == 2 && rel.count == 2u);
        assert(rel.findSlotVerified(6001u, 0u, pfVid1) < 0);
        assert(rel.findSlotVerified(6001u, 1u, pfVid1) < 0);
        assert(rel.findSlotVerified(6002u, 0u, pfVid2) >= 0);
        assert(rel.findSlotVerified(6003u, 0u, pfDesk) >= 0);

        // Idle reaping: before 60s both 6002 (planar video) and 6003 (BGRA desktop) survive.
        assert(rel.reapIdle(t0 + s::kIdlePublishedTtlNs, rFree) == 0u);
        assert(rel.count == 2u);
        // At kIdleVideoAuthoritativeTtlNs (60s): leaked planar video 6002 is reaped, while
        // static BGRA desktop window 6003 remains protected.
        assert(rel.reapIdle(t0 + s::kIdleVideoAuthoritativeTtlNs, rFree) == 1u);
        assert(relFreed == 3 && rel.count == 1u);
        assert(rel.findSlotVerified(6002u, 0u, pfVid2) < 0);
        assert(rel.findSlotVerified(6003u, 0u, pfDesk) >= 0);
        assert(rel.releaseOwner(kOwnerA, rFree) == 1u && relFreed == 4 && rel.count == 0u && rel.vramBytes == 0ull);
    }

    // Pressure reclamation: shrinkIdleStaging frees idle double-buffer BOs, and
    // evictOne(maxTier) enforces strict tier ordering (0 -> 1 -> 2 -> 3).
    {
        s::Table pr{};
        int pBo = 12000;
        int pFreed = 0;
        auto pAlloc = [&](uint32_t) -> int { return pBo++; };
        auto pFree = [&](int) { pFreed++; };
        const s::BackingProof pDesk = makeProof(65536ull, 0xe00000000ull);
        const s::BackingProof pVid = makeProof(65536ull, 0xe10000000ull);
        const s::BackingProof pMir = makeProof(65536ull, 0xe20000000ull);
        const s::BackingProof pUnpub = makeProof(65536ull, 0xe30000000ull);
        s::VerifiedResult vr{};
        const uint64_t t0 = 900000000000ull;

        assert(pr.reserveVerified(7001u, 0u, 80u, 128u, 128u, 65536u, kOwnerA, pDesk, pAlloc, pFree, &vr, false, t0));
        assert(pr.publishVerified(7001u, 0u, 80u, 128u, 128u, 65536u, 1u, kOwnerA, pDesk, &vr, t0));
        assert(pr.queryVerified(7001u, 0u, 80u, 128u, 128u, 65536u, 1u, kOwnerB, pDesk, &vr, t0));
        assert(pr.reserveVerified(7001u, 0u, 80u, 128u, 128u, 65536u, kOwnerA, pDesk, pAlloc, pFree, &vr, false, t0));
        assert(pr.publishVerified(7001u, 0u, 80u, 128u, 128u, 65536u, 2u, kOwnerA, pDesk, &vr, t0)); // staging retained

        assert(pr.reserveVerified(7002u, 0u, 10u, 256u, 128u, 32768u, kOwnerA, pVid, pAlloc, pFree, &vr, false, t0));
        assert(pr.publishVerified(7002u, 0u, 10u, 256u, 128u, 32768u, 1u, kOwnerA, pVid, &vr, t0));
        assert(pr.queryVerified(7002u, 0u, 10u, 256u, 128u, 32768u, 1u, kOwnerB, pVid, &vr, t0));

        assert(pr.reserveVerified(7003u, 0u, 80u, 128u, 128u, 65536u, kOwnerA, pMir, pAlloc, pFree, &vr, false, t0));
        assert(pr.publishVerified(7003u, 0u, 80u, 128u, 128u, 65536u, 1u, kOwnerA, pMir, &vr, t0));

        assert(pr.reserveVerified(7004u, 0u, 80u, 128u, 128u, 65536u, kOwnerA, pUnpub, pAlloc, pFree, &vr, false, t0));

        assert(pr.shrinkIdleStaging(pFree) == 1u && pFreed == 1);
        assert(pr.evictOne(0u, pFree) && pr.findSlotVerified(7004u, 0u, pUnpub) < 0);
        assert(!pr.evictOne(0u, pFree));
        assert(pr.evictOne(1u, pFree) && pr.findSlotVerified(7003u, 0u, pMir) < 0);
        assert(pr.evictOne(2u, pFree) && pr.findSlotVerified(7002u, 0u, pVid) < 0);
        assert(!pr.evictOne(2u, pFree) && pr.findSlotVerified(7001u, 0u, pDesk) >= 0);
        assert(pr.evictOne(3u, pFree) && pr.count == 0u && pr.vramBytes == 0ull);
    }

    std::puts("Navi33 shared GPU IOSurface registry tests passed");
    return 0;
}
