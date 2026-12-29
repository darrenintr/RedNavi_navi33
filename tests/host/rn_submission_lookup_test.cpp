// SPDX-License-Identifier: BSD-3-Clause
// CPU-only checks of the locked BO searches and IB revalidation in kern_probe.
#include "rn_bo_exports.h"
#include "rn_free_slot.h"
#include "rn_va_ranges.h"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

namespace {

void allocationOrder() {
    constexpr uint32_t cap = 65536;
    std::vector<bool> occupied(cap);
    rn_slots::FreeCursor cursor;
    unsigned probes = 0;
    auto find = [&](uint32_t limit) {
        return cursor.find(limit, [&](uint32_t i) {
            assert(i < limit);
            ++probes;
            return bool(occupied[i]);
        });
    };

    // Global BO array grows at its high water mark. Repeating a preflight
    // (including a failed import) must never consume a slot.
    for (uint32_t i = 0; i < cap; ++i) {
        assert(find(i) == i);
        assert(find(i) == i);
        occupied[i] = true;
    }
    assert(find(cap) == cap);
    assert(probes == cap);

    // Another thread can claim the preflight result while wiring pages.
    // Reacquiring the lock must observe a lower newly released slot too.
    occupied[50] = false;
    cursor.released(50);
    assert(find(cap) == 50);
    occupied[50] = true;
    assert(find(cap) == cap);
    occupied[15] = false;
    cursor.released(15);
    occupied[42] = false;
    cursor.released(42);
    assert(find(cap) == 15);
    occupied[15] = true;
    assert(find(cap) == 42);

    // A second, fixed-size table models the per-client handle allocator.
    cursor = {};
    constexpr uint32_t handles = 32768;
    occupied.assign(handles, false);
    probes = 0;
    for (uint32_t i = 0; i < handles; ++i) {
        assert(find(handles) == i);
        occupied[i] = true;
    }
    assert(find(handles) == handles);
    assert(probes == 2 * handles);
    std::mt19937 rng(0x7480);
    constexpr uint32_t n = 257;
    occupied.assign(n, false);
    cursor = {};
    for (unsigned k = 0; k < 50000; ++k) {
        const uint32_t slot = rng() % n;
        if (rng() & 1) {
            occupied[slot] = false;
            cursor.released(slot);
        } else {
            uint32_t ref = 0;
            while (ref < n && occupied[ref]) ++ref;
            assert(find(n) == ref);
            if (ref < n && (rng() % 5)) occupied[ref] = true;
        }
    }
}

void exportLifetime() {
    struct Entry { bool used; int boIdx; uint64_t metadata; };
    constexpr unsigned capacity = 1024;
    Entry entries[capacity] {};
    rn_bo::ExportSlots<capacity> exports;
    uint16_t links[capacity + 1] {};
    // No export, no table access even when all 1,024 slots are in use.
    for (int i = 0; i < int(capacity); ++i) {
        const unsigned slot = exports.acquire(entries, i, links[i]);
        assert(slot == unsigned(i) && links[i] == slot + 1);
        entries[slot].metadata = slot + 100;
    }
    exports.drop(static_cast<Entry *>(nullptr), capacity, links[capacity]);
    assert(exports.limit() == capacity);
    assert(exports.acquire(entries, capacity, links[capacity]) == capacity);
    assert(!links[capacity]);
    assert(exports.acquire(entries, 0, links[0]) == 0 && entries[0].metadata == 100);
    // A stale reverse link must never retrieve or clear another object's entry.
    uint16_t stale = links[0];
    assert(exports.acquire(entries, 1, stale) == capacity);
    exports.drop(entries, 1, stale);
    assert(!stale && entries[0].used && entries[0].metadata == 100);

    exports.drop(entries, 1, links[1]);
    assert(!links[1] && !entries[1].used && !entries[1].metadata);
    assert(exports.acquire(entries, capacity, links[capacity]) == 1);
    assert(entries[1].boIdx == int(capacity) && !entries[1].metadata);
    exports.drop(entries, 1, links[1]);
    assert(entries[1].used);
    for (unsigned i = 2; i < capacity; ++i) exports.drop(entries, i, links[i]);
    assert(exports.limit() == 2);
    exports.drop(entries, capacity, links[capacity]);
    exports.drop(entries, 0, links[0]);
    assert(exports.limit() == 0);
    assert(exports.acquire(entries, 0, links[0]) == 0);
    assert(!entries[0].metadata);
}

struct Map {
    uint64_t va, size;
    bool used, prt;
};

struct Table {
    std::vector<Map> entries;
    mutable unsigned probes {0};
    const Map &operator[](uint32_t i) const {
        ++probes;
        return entries.at(i);
    }
};

void chainLookups() {
    constexpr uint32_t count = 65536;
    Table maps {std::vector<Map>(count)};
    rn_va::IbMapHints hints[4];
    for (uint32_t i = 0; i < count; ++i)
        maps.entries[i] = {0x10000ull + i * 4096ull, 4096, true, false};

    auto chain = [&](unsigned frame) {
        for (unsigned i = 0; i < 4; ++i) {
            const auto &m = maps.entries[count - 1 - 4 * frame - i];
            assert(hints[i].contains(maps, count, {m.va + 512, 3584}));
        }
    };
    chain(0);
    maps.probes = 0;
    for (unsigned i = 0; i < 100; ++i) chain(0);
    assert(maps.probes == 400);  // one live check per IB, even after a wait
    for (unsigned i = 1; i < 4; ++i) chain(i);
    maps.probes = 0;
    for (unsigned i = 0; i < 100; ++i) chain(i % 4);
    assert(maps.probes <= 1600);
    chain(4); // evict and refill
    chain(0);

    const uint64_t va = maps.entries.back().va;
    auto has = [&](uint64_t start, uint64_t length) {
        return hints[0].contains(maps, count, {start, length});
    };
    assert(has(va, 4096) && has(va + 4092, 4));
    assert(!has(va + 4092, 8) && !has(va - 4, 8));
    assert(!has(UINT64_MAX - 3, 8) && !has(va, UINT64_MAX));
    // The same slot changes while the lock is released for a sync or VMID wait.
    maps.entries.back().prt = true;
    assert(!has(va, 4));
    maps.entries.back() = {va, 4096, false, false};
    assert(!has(va, 4));
    maps.entries.back() = {va, 1024, true, false};
    assert(has(va, 1024) && !has(va, 1028));
    maps.entries.back() = {va + 4096, 4096, true, false};
    assert(!has(va, 4));
    maps.entries[7] = {va, 4096, true, false};
    assert(has(va, 4));
    maps.entries.resize(7);
    assert(!hints[0].contains(maps, 7, {va, 4}));
    assert(!hints[0].contains(maps, 0, {va, 4}));
}

void randomizedRevalidation() {
    constexpr unsigned n = 127;
    Map maps[n] {};
    std::mt19937 rng(0x7600);
    rn_va::IbMapHints hints;
    for (unsigned k = 0; k < 50000; ++k) {
        const unsigned slot = rng() % n;
        maps[slot] = {4096ull * (slot + 1), 4ull * (1 + rng() % 1024), bool(rng() % 4), !(rng() % 5)};
        const unsigned limit = rng() % (n + 1);
        const rn_va::Range ib {4ull * (rng() % ((n + 1) * 1024)), 4ull * (1 + rng() % 512)};
        bool ref = false;
        for (unsigned i = 0; i < limit; ++i) {
            const auto &m = maps[i];
            if (m.used && !m.prt && ib.va >= m.va && ib.va + ib.size <= m.va + m.size) ref = true;
        }
        assert(hints.contains(maps, limit, ib) == ref);
    }
}
} // namespace

int main() {
    allocationOrder();
    exportLifetime();
    chainLookups();
    randomizedRevalidation();
    std::puts("rn_submission_lookup_test: PASS");
}
