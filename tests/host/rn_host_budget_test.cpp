// SPDX-License-Identifier: BSD-3-Clause
#include "rn_host_budget.h"
#include <cassert>
#include <cstdio>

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
    t.begin(16 * MiB, true);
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
        assert(slots[i]);
    }
    assert(!t.charge(999, 4096, 65 * 4096) && !t.charge(0, 4096, 66 * 4096));
    assert(t.unattributed == 2);
    t.release(0, 4096);
    t.release(0, 4096);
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
    reservations();
    lifetime();
    std::puts("host budget: hard caps, display reserve, concurrent wiring and creator accounting passed");
}
