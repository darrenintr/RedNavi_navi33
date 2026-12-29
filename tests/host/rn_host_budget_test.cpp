// SPDX-License-Identifier: BSD-3-Clause
#include "rn_host_budget.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <iterator>
#include <random>

using namespace rn_host_budget;
constexpr uint64_t MiB = 1ull << 20;
constexpr Bytes limits {4096 * MiB, 2048 * MiB};

static void replay() {
    constexpr uint64_t snapshot = 1920ull * 1080 * 4;
    constexpr uint64_t ordinary = limits.total - reserve(limits.total);
    constexpr bool application = protect(true, true, false, true, false);
    constexpr bool compositor = protect(true, true, false, true, true);
    static_assert(application && !compositor);
    static_assert(protect(true, false, false, true, false));
    static_assert(protect(true, true, false, false, false));
    static_assert(!protect(true, false, false, false, false));
    static_assert(!protect(true, true, true, true, false));
    static_assert(!protect(false, true, false, true, false));
    static_assert(reserve(limits.total) == 128 * MiB && reserve(limits.imported) == 128 * MiB);
    static_assert(reserve(64 * MiB) == 8 * MiB && reserve(4096) == 0);
    static_assert(reserve(0) == 0 && reserve(UINT64_MAX) == 128 * MiB);
    // With only seven MiB left, even the compositor cannot exceed the hard cap.
    assert(check(limits, {4089 * MiB, 301 * MiB}, {}, snapshot, true, compositor) == Result::Total);
    Bytes live {ordinary - 16 * MiB, 301 * MiB};
    assert(check(limits, live, {}, 16 * MiB, false, application) == Result::Ok);
    live.total += 16 * MiB;
    assert(check(limits, live, {}, 4096, false, application) == Result::Display);
    assert(check(limits, live, {}, 16 * MiB, false, application) == Result::Display);
    assert(check(limits, live, {}, snapshot, true, application) == Result::Display);
    unsigned count = 0;
    while (check(limits, live, {}, snapshot, true, compositor) == Result::Ok) {
        live.total += snapshot;
        live.imported += snapshot;
        ++count;
        assert(live.total <= limits.total);
    }
    assert(count == 16);
    assert(check(limits, live, {}, snapshot, true, compositor) == Result::Total);
    assert(check(limits, {1920 * MiB, 1920 * MiB}, {}, 4096, true, application) == Result::Display);
    assert(check(limits, {1920 * MiB, 1920 * MiB}, {}, 4096, false, application) == Result::Ok);
    assert(check(limits, {1920 * MiB, 1920 * MiB}, {}, 128 * MiB, true, compositor) == Result::Ok);
    assert(check(limits, {2048 * MiB, 2048 * MiB}, {}, 4096, true, compositor) == Result::Import);
    assert(check(limits, {}, {}, UINT64_MAX, false, false) == Result::Total);
    assert(!fits(UINT64_MAX, UINT64_MAX, 1, 1) && !fits(4096, 8192, 0, 1));
}

static void decisions() {
    // Sum page counts in the reference model. Even the largest byte inputs
    // have only 52 bits of whole pages, so adding the request cannot wrap.
    constexpr uint64_t page = 4096, pagesPerGiB = 1024 * MiB / page, maxBo = 2 * pagesPerGiB;
    constexpr uint64_t caps[] = {7, 8, pagesPerGiB - 1, pagesPerGiB, 4 * pagesPerGiB, UINT64_MAX / page};
    auto reserved = [](uint64_t pages) { return std::min(pages / 8, 128 * MiB / page); };
    constexpr unsigned seed = 0x748033;
    std::mt19937_64 rng(seed);
    auto pick = [&](uint64_t top) { return rng() % (top + 1); };
    // Keep the hard limit within reach of a single 2 GiB request.
    auto used = [&](uint64_t cap) { return cap - pick(std::min(cap, maxBo)); };
    for (unsigned i = 0; i < 100000; ++i) {
        const uint64_t total = caps[i % std::size(caps)];
        const uint64_t imports = 1 + rng() % total;
        const uint64_t charged = used(total);
        const uint64_t imported = used(std::min(imports, charged));
        // Split each kind of backing separately, so imports are always a subset.
        const uint64_t pendingImports = pick(imported);
        const uint64_t pendingTotal = pendingImports + pick(charged - imported);
        const Bytes cap {total * page, imports * page};
        const Bytes live {(charged - pendingTotal) * page, (imported - pendingImports) * page};
        const Bytes pending {pendingTotal * page, pendingImports * page};
        assert(reserve(cap.total) == reserved(total) * page);
        assert(reserve(cap.imported) == reserved(imports) * page);

        const bool isImport = rng() & 1;
        const bool targetImport = isImport && (rng() & 1);
        const uint64_t left = targetImport ? imports - imported : total - charged;
        const uint64_t ordinary = left - std::min(left, reserved(targetImport ? imports : total));
        const uint64_t sizes[] = {1, left, left + 1, ordinary, ordinary + 1, 1 + rng() % maxBo};
        const uint64_t request = std::clamp(sizes[rng() % std::size(sizes)], uint64_t{1}, maxBo);
        const Result hard = charged + request > total ? Result::Total :
                            isImport && imported + request > imports ? Result::Import : Result::Ok;
        const bool intoReserve = charged + request + reserved(total) > total ||
                                 (isImport && imported + request + reserved(imports) > imports);
        const bool scanout = rng() & 1, hasOwner = rng() & 1;
        const auto verify = [&](bool keep, Result expected) {
            const Result actual = check(cap, live, pending, request * page, isImport, keep);
            if (actual != expected)
                std::fprintf(stderr, "budget seed 0x%x sample %u keepDisplay=%d\n", seed, i, keep);
            assert(actual == expected);
        };
        const bool blocked = hard == Result::Ok && intoReserve && (scanout || hasOwner);
        verify(protect(true, scanout, false, hasOwner, false), blocked ? Result::Display : hard);
        verify(protect(true, scanout, false, true, true), hard);
        if (!isImport) verify(protect(true, scanout, true, hasOwner, false), hard);
    }
}

static void reservations() {
    Tracker t {};
    const Bytes live {3952 * MiB, 1912 * MiB};
    assert(check(limits, live, {}, 8 * MiB, true, true) == Result::Ok);
    t.begin(8 * MiB, true);
    assert(check(limits, live, t.pending, 4096, true, true) == Result::Display);
    assert(check(limits, live, t.pending, 16 * MiB, false, true) == Result::Display);
    assert(check(limits, live, t.pending, 8 * MiB, false, true) == Result::Ok);
    t.begin(8 * MiB, false);
    assert(check(limits, live, t.pending, 128 * MiB, true, false) == Result::Ok);
    assert(check(limits, live, t.pending, 128 * MiB + 1, true, false) == Result::Total);
    // Failed wiring and an owner that lost display privileges before commit.
    t.end(8 * MiB, true);
    assert(t.pending.total == 8 * MiB && !t.pending.imported);
    assert(check(limits, live, t.pending, 16 * MiB, true, false) == Result::Ok);
    t.begin(16 * MiB, true);
    assert(t.pending.total == 24 * MiB && t.pending.imported == 16 * MiB);
    t.end(16 * MiB, true);
    assert(check(limits, live, t.pending, 16 * MiB, true, true) == Result::Display);
    t.end(8 * MiB, false);
    assert(!t.pending.total && !t.pending.imported && !t.live);
}

static void lifetime() {
    Tracker t {};
    const auto a = t.charge(101, MiB, MiB);
    const auto b = t.charge(202, 3 * MiB, 4 * MiB);
    const auto c = t.charge(101, 4 * MiB, 8 * MiB);
    assert(a && b && a != b && a == c && t.live == 3);
    assert(t.largest().pid == 101 && t.largest().bytes == 5 * MiB);
    t.release(a, MiB);
    t.release(c, 4 * MiB);
    assert(t.largest().pid == 202 && t.peakOwner.pid == 101 && t.peakBytes == 8 * MiB);
    t.release(b, 3 * MiB);
    assert(!t.live && !t.largest().pid);
    uint8_t slots[Tracker::capacity] {};
    for (uint32_t i = 0; i < Tracker::capacity; ++i) {
        slots[i] = t.charge(static_cast<int32_t>(i + 1), 4096, (i + 1) * 4096);
        assert(slots[i] && slots[i] <= Tracker::capacity);
    }
    const auto overflow = t.charge(999, 4096, (Tracker::capacity + 1) * 4096);
    const auto kernel = t.charge(0, 4096, (Tracker::capacity + 2) * 4096);
    assert(!overflow && !kernel && t.unattributed == 2);
    // A hole before an existing creator must not split its accounting.
    t.release(slots[0], 4096);
    const auto extra = t.charge(2, 4096, (Tracker::capacity + 2) * 4096);
    assert(extra == slots[1] && t.largest().pid == 2 && t.largest().bytes == 8192);
    const auto reused = t.charge(999, 4096, (Tracker::capacity + 3) * 4096);
    assert(reused == slots[0] && t.owners[reused - 1].pid == 999);
    // The first backing from PID 999 still has link zero.
    t.release(overflow, 4096);
    t.release(kernel, 4096);
    assert(!t.unattributed && t.live == Tracker::capacity + 1 && t.owners[reused - 1].bytes == 4096);
    t.release(extra, 4096);
    for (auto slot : slots) t.release(slot, 4096);
    for (int pid = 1; pid <= 100000; ++pid) {
        auto slot = t.charge(pid, 256 * 1024, 256 * 1024);
        assert(slot && t.largest().pid == pid);
        t.release(slot, 256 * 1024);
    }
    assert(!t.live && !t.unattributed && !t.largest().bytes);
}

int main() {
    replay();
    decisions();
    reservations();
    lifetime();
    std::puts("host budget: hard caps, display reserve, concurrent wiring and creator accounting passed");
}
