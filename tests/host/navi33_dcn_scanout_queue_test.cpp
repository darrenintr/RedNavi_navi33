#include "rn_dcn_scanout.h"
#include <cassert>
#include <cstdio>

using rn_dcn_scanout::busyMask;

static void twoSlots() {
    rn_dcn_scanout::Queue queue;
    uint64_t firstToken = 0, secondToken = 0, thirdToken = 0;
    assert(queue.acquire(12, 0, firstToken) == 0);
    assert(queue.take(12, 4) == 0);
    const uint32_t first = queue.acquire(12, 0, firstToken);
    const uint32_t second = queue.acquire(12, 0, secondToken);
    assert(first == 1 && second == 2);
    assert(queue.acquire(12, 0, thirdToken) == 0);
    assert(queue.take(12, 4) == 0);
    assert(!queue.finish(first, secondToken, 4, true));
    assert(queue.finish(first, firstToken, 4, true));
    assert(queue.take(12, 3) == 0);
    assert(queue.take(12, 4) == first);
    assert(queue.take(12, 4) == 0);
    assert(queue.acquire(12, busyMask(first, 0), thirdToken) == 0);
    assert(queue.finish(second, secondToken, 5, false));
    assert(queue.acquire(12, busyMask(first, 0), thirdToken) == second);
    assert(!queue.finish(second, secondToken, 5, true));
    assert(queue.finish(second, thirdToken, 5, true));
    assert(queue.take(12, 5) == second);
    queue.clear();
    assert(queue.acquire(12, busyMask(second, 0), firstToken) == 0);
    assert(!queue.finish(2, thirdToken, 5, true));
    assert(!queue.finish(3, thirdToken, 5, true));      // no third surface with two slots
}

static void threeSlots() {
    rn_dcn_scanout::Queue queue;
    queue.setCount(3);
    assert(queue.slotCount() == 3);
    queue.observe(7);
    uint64_t t1 = 0, t2 = 0, t3 = 0, t4 = 0;
    // Frame 1 on surface 1: rendered, presented (pending), then scanned.
    assert(queue.acquire(7, 0, t1) == 1);
    assert(queue.finish(1, t1, 10, true));
    assert(queue.take(7, 10) == 1);
    // Surface 1 is latched (pending); the next frame gets surface 2 at once.
    assert(queue.acquire(7, busyMask(0, 1), t2) == 2);
    assert(queue.finish(2, t2, 11, true));
    assert(queue.take(7, 11) == 2);
    // Surface 1 is scanned, 2 is pending: the renderer still has surface 3.
    assert(queue.acquire(7, busyMask(1, 2), t3) == 3);
    // Nothing else is free while 3 is in flight.
    assert(queue.acquire(7, busyMask(1, 2), t4) == 0);
    assert(queue.finish(3, t3, 12, true));
    assert(queue.take(7, 12) == 3);
    // 2 is scanned, 3 pending: surface 1 is free again.
    assert(queue.acquire(7, busyMask(2, 3), t4) == 1);
    // A superseded completed frame is evicted before an older one.
    assert(queue.finish(1, t4, 13, true));
    uint64_t t5 = 0;
    assert(queue.acquire(7, busyMask(2, 3), t5) == 1);   // surface 1 completed but not taken: reusable
    assert(!queue.finish(1, t4, 13, true));              // the old lease is stale
    // Shrinking drops leases on surfaces that no longer exist.
    queue.setCount(2);
    assert(!queue.finish(3, t3, 12, true));
    std::puts("DCN scanout queue: two-slot and three-slot (scanned + pending + free) checks passed");
}

static void interleavedDestinations() {
    rn_dcn_scanout::Queue queue;
    queue.setCount(3);
    queue.observe(7);
    queue.observe(8);
    uint64_t a = 0, b = 0;
    const uint32_t early = queue.acquire(7, 0, a);
    const uint32_t late = queue.acquire(8, 0, b);
    assert(queue.finish(early, a, 10, true));
    assert(queue.finish(late, b, 20, true));
    assert(queue.take(8, 20) == late);
    queue.didPresent(8, 20, late);
    assert(queue.alreadyPresented(8, 20, late));
    assert(!queue.alreadyPresented(8, 20, early));
    assert(!queue.alreadyPresented(8, 21, late));
    assert(!queue.alreadyPresented(8, 20, 0));
    assert(queue.take(7, 10) == early);

    // A denied render request invalidates the repeated presentation too.
    uint64_t denied = 0;
    assert(queue.acquire(8, busyMask(early, late) | (1u << 3), denied) == 0);
    assert(!queue.alreadyPresented(8, 20, late));
    const uint32_t newer = queue.acquire(8, busyMask(early, late), b);
    assert(newer == 3);
    queue.didPresent(8, 20, late);
    assert(!queue.alreadyPresented(8, 20, late));
    assert(queue.finish(newer, b, 21, true));
    assert(queue.take(8, 21) == newer);

    // 32-slot LRU keeps actively presented destinations alive across rotating swapchains.
    rn_dcn_scanout::Queue lru;
    lru.observe(100);
    for (uint32_t id = 101; id <= 131; id++) lru.observe(id);
    assert(lru.knows(100));
    lru.observe(100); // touch 100 so 101 becomes the LRU victim
    lru.observe(200);
    assert(lru.knows(100) && lru.knows(200) && !lru.knows(101));
    lru.forget(100);
    lru.forget(0);
    lru.forget(777);
    assert(!lru.knows(100) && lru.knows(131) && lru.knows(200));
    lru.observe(131);
    lru.observe(300);
    lru.observe(400);
    assert(lru.knows(131) && !lru.knows(102) && lru.knows(103));
}

static void asyncPendingFenceSlots() {
    rn_dcn_scanout::Queue queue;
    queue.setCount(3);
    queue.observe(42);
    uint64_t t1 = 0, t2 = 0;
    const uint32_t s1 = queue.acquire(42, 0, t1);
    assert(s1 == 1);
    // Reject invalid fence owner/seq.
    assert(!queue.finishPending(s1, t1, 7, 0, 0x80000001u));
    assert(!queue.finishPending(s1, t1, 7, 3, 0));
    // Valid pending GPU fence attaches owner+seq to the completed lease.
    assert(queue.finishPending(s1, t1, 7, 3, 0x80000005u));
    uint32_t owner = 0, seq = 0;
    assert(queue.slotFence(s1, owner, seq) && owner == 3 && seq == 0x80000005u);
    // Busy mask with armed surface keeps the armed slot protected.
    const uint32_t s2 = queue.acquire(42, busyMask(0, 0, s1), t2);
    assert(s2 == 2);
    assert(queue.finish(s2, t2, 8, true));
    assert(!queue.slotFence(s2, owner, seq));
    // Taking s1 returns its attached fence (owner, seq) and clears the slot.
    owner = seq = 0;
    assert(queue.take(42, 7, &owner, &seq) == s1);
    assert(owner == 3 && seq == 0x80000005u);
    assert(!queue.slotFence(s1, owner, seq));
    // Taking a lease is not EOP. Even if the flip is cancelled, the
    // writer still protects this physical slot across mode changes.
    uint64_t t3 = 0;
    assert(!queue.acquire(42,busyMask(2,3),t3));
    queue.clear();
    queue.setCount(1);
    queue.observe(42);
    assert(!queue.acquire(42,0,t3));
    auto wrong = [](uint32_t o, uint32_t n) { return o == 4 && n == 0x80000005u; };
    auto done = [](uint32_t o, uint32_t n) { return o == 3 && n == 0x80000005u; };
    assert(queue.retireFences(wrong) == busyMask(1,0));
    assert(!queue.acquire(42,0,t3));
    assert(!queue.retireFences(done) && queue.acquire(42,0,t3) == 1);

    // A later seed can consume an older publication without ever
    // returning the earlier fence to the presentation caller.
    queue.setCount(3);
    assert(queue.finishPending(1,t3,10,3,0x80000005u));
    assert(queue.acquire(42,0,t2) == 2);
    assert(queue.finish(2,t2,11,true) && queue.take(42,11) == 2);
    assert(!queue.take(42,10) && !queue.slotFence(1,owner,seq));
    assert(queue.reservedMask() == busyMask(1,0));
    assert(!queue.acquire(42,busyMask(2,3),t1));
    assert(!queue.retireFences(done));
    assert(queue.acquire(42,busyMask(2,3),t1) == 1);

    // A pending armed slot is already in the busy mask. Selecting a
    // different slot must not immediately query its fence a second time.
    unsigned polls = 0;
    auto pending = [&](uint32_t, uint32_t) { ++polls; return false; };
    constexpr uint32_t tag = 6, end = 0x80000102u;
    assert(!queue.fenceReached(1,3,0x80000005u,pending) && !polls); // previous lease expired
    assert(queue.finishPending(1,t1,12,tag,end) && queue.take(42,12,&owner,&seq) == 1);
    assert(!queue.fenceReached(0,tag,end,pending) && !queue.fenceReached(4,tag,end,pending));
    assert(!queue.fenceReached(1,tag + 1,end,pending) && !queue.fenceReached(1,tag,end + 1,pending));
    assert(!polls && !queue.fenceReached(1,tag,end,pending) && polls == 1);
    assert(queue.retireFences(pending,busyMask(0,0,1)) == busyMask(1,0) && polls == 1);
    assert(!queue.acquire(42,busyMask(2,3),t2));
    // The closing producer alone still has the completed fence page.
    // After close, a fresh lookup would always return "not reached".
    assert(!queue.retireFences([&](uint32_t o, uint32_t s) {
        ++polls;
        return o == tag && s == end;
    }) && polls == 2);
    assert(queue.fenceReached(1,tag,end,pending) && polls == 2);
    assert(!queue.fenceReached(1,tag,end + 1,pending) && polls == 2);
    assert(!queue.acquire(42,busyMask(1,2,3),t2)); // EOP alone does not retire the display
    assert(queue.acquire(42,busyMask(2,3),t2) == 1);
    assert(!queue.fenceReached(1,tag,end,pending) && polls == 2);
    assert(queue.finishPending(1,t2,13,tag,end));
    assert(!queue.fenceReached(1,tag,end,pending) && polls == 3);
    assert(queue.fenceReached(1,tag,end,[](uint32_t, uint32_t) { return true; }));
    assert(queue.take(42,13,&owner,&seq) == 1 && !owner && !seq);
    assert(queue.fenceReached(1,tag,end,pending) && polls == 3);
}

static void modeChangeBeforeFinish() {
    // The old geometry disappeared while its producer still held the VA.
    // A change of mode cannot stand in for FINISH, or FINISH for EOP.
    rn_dcn_scanout::Queue q;
    uint64_t a = 0, b = 0, c = 0, next = 0;
    q.setCount(3);
    q.observe(8);
    assert(q.acquire(8,0,a) == 1 && q.acquire(8,0,b) == 2 && q.acquire(8,0,c) == 3);
    q.clear();
    q.setCount(2);
    q.clear();
    q.observe(8);
    assert(!q.acquire(8,0,next));
    assert(q.reservedMask() == busyMask(1,2,3));
    assert(!q.finish(1,b,44,true));
    assert(!q.finishPending(2,a,44,9,11));
    assert(!q.acquire(8,0,next));
    // A GPU-complete publication acknowledges its writer only. No stale
    // frame can become READY for the new layout. ABORT releases just B.
    assert(!q.finish(1,a,44,true) && !q.take(8,44));
    assert(q.finish(2,b,0,false));
    assert(q.acquire(8,0,next) == 1 && next > c);
    assert(!q.finish(1,a,0,false) && q.finish(1,next,0,false));
    assert(!q.finishPending(3,c,45,9,11));
    assert(!q.finish(3,c,45,false));
    q.setCount(3);
    assert(!q.take(8,45) && !q.acquire(8,busyMask(1,2),next));
    auto done = [](uint32_t o, uint32_t s) { return o == 9 && s == 11; };
    assert(q.retireFences([](uint32_t, uint32_t){ return false; }) == busyMask(3,0));
    assert(!q.retireFences(done) && q.acquire(8,busyMask(1,2),next) == 3);
    // Shrinking alone also prevents reissuing an unreported write on grow.
    q.setCount(1);
    q.setCount(3);
    assert(!q.acquire(8,busyMask(1,2),a) && q.finish(3,next,0,false));

    // Closing a control connection does not wait on another connection's
    // DMA. Even a matching token from a new owner cannot free that slot.
    assert(q.acquire(8,0,a) == 1 && q.acquire(8,0,b) == 2);
    q.clear();
    assert(!q.quarantinedSlots() && q.retireFences(done) == busyMask(1,2));
    assert(q.finish(1,a,0,false));
    q.clear(true);
    q.clear();
    q.observe(8);
    assert(!q.finish(2,b,0,false) && !q.finish(2,b,46,true));
    assert(!q.finishPending(2,b,46,9,11) && q.quarantinedSlots() == 1);
    assert(q.retireFences(done) == busyMask(2,0) && q.reservedMask() == busyMask(2,0));
    assert(rn_dcn_scanout::pickCpuSlot(3,busyMask(1,3) | q.retireFences(done),1) == 0);
    assert(q.acquire(8,busyMask(1,0),next) == 3);
    assert(q.finishPending(3,next,47,9,11));
    q.clear(true);
    assert(q.quarantinedSlots() == 1 && q.retireFences(done) == busyMask(2,0));
}

static void retiredFrameWriters() {
    rn_dcn_scanout::Queue queue;
    queue.setCount(3);
    queue.observe(42);
    uint64_t a = 0, b = 0, next = 0;
    assert(queue.acquire(42, 0, a) == 1);
    assert(queue.finishPending(1, a, 7, 3, 0x80000005u));
    assert(queue.acquire(42, 0, b) == 2);
    assert(queue.finishPending(2, b, 8, 4, 0x80000006u));

    // Taking the newest seed retires both records. A framebuffer restore
    // can now drop the armed flip, but neither slot is safe to write.
    uint32_t owner = 0, seq = 0;
    assert(queue.take(42, 8, &owner, &seq) == 2);
    assert(owner == 4 && seq == 0x80000006u);
    assert(!queue.take(42, 7) && queue.reservedMask() == busyMask(1, 2));
    queue.retireFences([](uint32_t, uint32_t) { return false; });
    assert(!queue.acquire(42, busyMask(3, 0), next));
    assert(queue.acquire(42, 0, next) == 3);
    assert(queue.finish(3, next, 9, false));

    // A mode change removes old destinations without certifying GPU work.
    queue.clear();
    assert(!queue.knows(42));
    queue.observe(43);
    queue.retireFences([](uint32_t id, uint32_t fence) { return id == 4 && fence == 0x80000006u; });
    assert(!queue.acquire(43, busyMask(2, 3), next));
    assert(queue.acquire(43, busyMask(3, 0), next) == 2);
    queue.retireFences([](uint32_t id, uint32_t fence) { return id == 3 && fence == 0x80000005u; });
    assert(queue.acquire(43, busyMask(3, 0), next) == 1);
    assert(queue.finishPending(1, next, 10, 5, 0x80000007u));
    queue.retireFences([](uint32_t, uint32_t) { return true; });
    assert(queue.take(43, 10, &owner, &seq) == 1 && !owner && !seq);

    // Temporarily hiding a slot cannot stop a write into the same VRAM.
    const uint32_t busy = busyMask(1, 2);
    assert(queue.acquire(43, busy, next) == 3);
    assert(queue.finishPending(3, next, 11, 6, 0x80000008u));
    queue.setCount(2);
    queue.setCount(3);
    assert(!queue.take(43, 11) && !queue.acquire(43, busy, next));
    queue.retireFences([](uint32_t id, uint32_t fence) { return id == 6 && fence == 0x80000008u; });
    assert(queue.acquire(43, busy, next) == 3);
    assert(queue.finishPending(3, next, 12, 7, 0x80000009u));
    queue.clear(); // Even a reset does not prove completion of a GPU write.
    queue.observe(44);
    assert(!queue.acquire(44, busy, next));
    queue.retireFences([](uint32_t id, uint32_t fence) { return id == 7 && fence == 0x80000009u; });
    assert(queue.acquire(44, busy, next) == 3);
}

static void cpuScanoutWait() {
    using rn_dcn_scanout::CpuSlotWait;
    constexpr uint64_t start = 123456789ull;
    auto checkBudget = [](uint64_t period, uint64_t budget) {
        CpuSlotWait wait;
        assert(wait.retry(start, period));
        assert(wait.retry(start + budget - 1, period));
        // Another pending flip or a new mode cannot extend the wait.
        assert(!wait.retry(start + budget, 50000000ull));
    };
    checkBudget(0, 20000000ull);
    checkBudget(10000000ull, 20000000ull);   // 100 Hz
    checkBudget(16666667ull, 20000000ull);   // 60 Hz
    checkBudget(33333333ull, 35333333ull);   // 30 Hz
    checkBudget(41666667ull, 43666667ull);   // 24 Hz
    checkBudget(UINT64_MAX, 50000000ull);    // no overflow or unbounded wait

    // The old twenty-poll loop fell back before this 30 Hz flip latched.
    CpuSlotWait wait;
    for (unsigned ms = 0; ms <= 32; ++ms) {
        const uint32_t busy = ms < 32 ? busyMask(1, 3, 2) : busyMask(3, 0);
        const uint32_t slot = rn_dcn_scanout::pickCpuSlot(3, busy, 3);
        if (ms == 32) assert(slot == 1);
        else assert(!slot && wait.retry(start + ms * 1000000ull, 33333333ull));
    }
}

static void supersededPendingFence() {
    rn_dcn_scanout::Queue queue;
    queue.observe(42);
    uint64_t first = 0, second = 0, next = 0;
    assert(queue.acquire(42, 0, first) == 1);
    assert(queue.acquire(42, 0, second) == 2);
    assert(queue.finishPending(1, first, 7, 3, 5));
    assert(queue.finishPending(2, second, 8, 4, 9));

    // Presenting a newer seed transfers only its fence to the display.
    // The old seed is no longer presentable, but its GPU copy is still live.
    uint32_t owner = 0, seq = 0;
    assert(queue.take(42, 8, &owner, &seq) == 2 && owner == 4 && seq == 9);
    assert(!queue.slotFence(2, owner, seq));
    assert(queue.take(42, 7) == 0);
    assert(!queue.slotFence(1, owner, seq));
    assert(queue.reservedMask() == busyMask(1, 2));
    queue.didPresent(42, 8, 2);
    assert(queue.alreadyPresented(42, 8, 2));
    // acquireDirectScanout marks unfinished slot fences busy until the EOP.
    assert(!queue.acquire(42, busyMask(2, 1), next));
    assert(!queue.acquire(42, busyMask(2, 0), next));
    assert(queue.retireFences([](uint32_t o, uint32_t f) { return o == 3 && f == 5; }) == busyMask(2, 0));
    assert(queue.acquire(42, busyMask(2, 0), next) == 1);
    assert(!queue.slotFence(1, owner, seq));
    assert(queue.finish(1, next, 9, true) && queue.take(42, 9) == 1);
}

static void cpuScanoutSlotSelection() {
    using rn_dcn_scanout::pickCpuSlot;
    // Count == 0 returns 0 regardless of mask/lastSlot.
    assert(pickCpuSlot(0, 0, 0) == 0);
    assert(pickCpuSlot(0, 0, 2) == 0);

    // 2-slot alternating when inUse is busy.
    assert(pickCpuSlot(2, 0, 0) == 1);
    assert(pickCpuSlot(2, busyMask(1, 0), 1) == 2);
    assert(pickCpuSlot(2, busyMask(2, 0), 2) == 1);
    assert(pickCpuSlot(2, busyMask(1, 2), 1) == 0);

    // 3-slot round-robin when only inUse is busy.
    assert(pickCpuSlot(3, busyMask(1, 0), 1) == 2);
    assert(pickCpuSlot(3, busyMask(2, 0), 2) == 3);
    assert(pickCpuSlot(3, busyMask(3, 0), 3) == 1);

    // 3-slot with both inUse + pending busy picks the sole free 3rd slot.
    assert(pickCpuSlot(3, busyMask(1, 2), 1) == 3);
    assert(pickCpuSlot(3, busyMask(2, 3), 2) == 1);
    assert(pickCpuSlot(3, busyMask(3, 1), 3) == 2);

    // 3-slot with inUse + pending + superseded all busy returns 0.
    assert(pickCpuSlot(3, busyMask(1, 2, 3), 1) == 0);
    assert(pickCpuSlot(3, busyMask(2, 3, 1), 2) == 0);
    assert(pickCpuSlot(3, busyMask(3, 1, 2), 3) == 0);

    // Count > kMaxSlots is safely clamped to kMaxSlots (3).
    assert(pickCpuSlot(5, busyMask(1, 2), 1) == 3);
    assert(pickCpuSlot(5, busyMask(1, 2, 3), 1) == 0);

    // Out-of-range / 0 lastSlot starts cleanly at slot 1.
    assert(pickCpuSlot(3, 0, 0) == 1);
    assert(pickCpuSlot(3, 0, 99) == 1);
    assert(pickCpuSlot(3, busyMask(1, 0), 99) == 2);
    std::puts("DCN scanout queue: CPU scanout slot selection checks passed");
}

static void cpuWriterHandoff() {
    using namespace rn_dcn_scanout;
    CpuWriter writer;
    CpuScanoutSlot slot {2, 0, 8192, 4096};
    CpuScanoutLayout layout {32, 32, 128, 0, false};
    assert(writer.begin(slot, &layout) && layout.exclusive && writer.busy() == 2);
    auto stale = slot;
    ++stale.gen;
    assert(!writer.finish(stale) && !writer.expose(2));
    // A GPU takeover can use a different slot. A mode change invalidates
    // the pending flip but cannot release an unfinished CPU write.
    writer.invalidate();
    assert(!writer.begin(stale, &layout));
    Queue gpu;
    gpu.setCount(3);
    gpu.observe(77);
    uint64_t token = 0;
    assert(gpu.acquire(77, busyMask(1, 0, writer.busy()), token) == 3);
    assert(!writer.finish(slot) && !writer.busy());
    assert(writer.begin(slot, &layout) && layout.exclusive);
    assert(writer.finish(slot, 4096) && !writer.finish(slot));
    // A failed mapping cancels without a flip. A later writer can acquire.
    assert(writer.begin(slot, &layout) && writer.finish(slot));
    assert(writer.begin(slot, &layout) && writer.expose(1));
    assert(!writer.finish(slot, 512) && !writer.busy());
    assert(writer.begin(slot, &layout) && !layout.exclusive);
    assert(writer.finish(slot));
    // A legacy caller can abandon a mapping attempt without wedging the queue.
    CpuWriter legacy;
    assert(legacy.begin(slot, nullptr) && !legacy.busy());
    assert(legacy.begin(slot, nullptr) && !legacy.finish(slot, 512));
    assert(legacy.begin(slot, nullptr) && legacy.finish(slot));
}

static void cpuLayoutAndIntervals() {
    rn_dcn_scanout::CpuScanoutLayout layout {1920, 1080, 7680, 0, false};
    assert(layout.matches(1920, 1080, 7680, 0) && !layout.exclusive);
    assert(!layout.matches(1920, 1080, 7680, 1));
    assert(!layout.matches(1920, 1080, 8192, 0));
    assert(!layout.matches(1280, 1620, 5120, 0)); // same byte count, stale geometry
    rn_dcn_scanout::SubmitStats stats;
    uint64_t t = 1;
    constexpr uint64_t bytes = 1920 * 1080 * 4;
    stats.recordCpu(t, bytes, 0);
    stats.recordCpu(t += 10500000, bytes, bytes);
    stats.record(t += 12000000);
    stats.recordCpu(t += 16700000, bytes, 512);
    stats.record(t += 25000000);
    stats.record(t += 50000000);
    stats.record(t += 50000001); // idle
    stats.record(t); // a duplicate timestamp adds no interval
    for (auto n : stats.buckets) assert(n == 1);
    assert(stats.maxUs == 50000 && stats.cpuFlips == 3);
    assert(stats.cpuWritten == 2 * bytes - 512 && stats.cpuSkipped == bytes + 512);
    for (int i = 0; i < 1024; ++i) stats.recordCpu(t += 10000000, bytes, 0);
    assert(stats.buckets[0] == 1025 && stats.cpuWritten == 1026 * bytes - 512);
    rn_dcn_scanout::ExtraCpuStores extra;
    assert(!extra.record(bytes,0,true,true)); // already in P4
    assert(!extra.record(bytes,bytes + 1,true,false));
    assert(!extra.framebuffer.events && !extra.rejected.events);
    assert(extra.record(bytes,0,false,true)); // framebuffer, without slot
    assert(extra.record(bytes,512,true,false)); // lost ownership after stores
    assert(!extra.record(bytes,0,false,false)); // restore failed
    assert(extra.rejected.bytes == 2 * bytes - 512 && extra.rejected.events == 2);
    for (unsigned i = 2; i <= 1024; ++i)
        assert(extra.record(bytes,0,false,true) == (i % 8 == 0));
    assert(extra.framebuffer.bytes == 1024 * bytes && extra.framebuffer.events == 1024);
}

static void confirmedCpuRepeats() {
    using namespace rn_dcn_scanout;
    CpuWriter writer;
    CpuScanoutSlot slot {2,0,8192,8294400};
    CpuScanoutLayout layout {1920,1080,7680,0,false};
    uint64_t receipt = 0;
    assert(!writer.confirms(0,2) && !writer.confirms(1,0));
    assert(writer.begin(slot,&layout) && layout.exclusive);
    assert(writer.finish(slot,8294400,&receipt) && receipt);
    assert(writer.confirms(receipt,2) && !writer.confirms(receipt,1));
    assert(!writer.confirms(receipt,0) && !writer.confirms(receipt + 1,2));
    assert(!writer.confirms(receipt,4)); // private target has replaced the CPU frame
    const uint64_t old = receipt;
    assert(writer.begin(slot,&layout) && !writer.confirms(old,2));
    assert(writer.finish(slot,0,&receipt) && receipt && receipt != old);
    assert(!writer.confirms(old,2) && writer.confirms(receipt,2));
    writer.invalidate();
    assert(!writer.confirms(receipt,2));
    assert(writer.begin(slot,&layout));
    writer.invalidate();
    assert(!writer.finish(slot,0,&receipt) && !receipt);
    assert(writer.begin(slot,&layout) && writer.finish(slot,0,&receipt));
    assert(writer.confirms(receipt,2) && writer.expose(1) && !writer.confirms(receipt,2));
    assert(writer.begin(slot,&layout) && writer.finish(slot,0,&receipt) && !receipt);
    CpuWriter legacy;
    assert(legacy.begin(slot,nullptr) && legacy.finish(slot,0,&receipt) && !receipt);
    assert(legacy.begin(slot,&layout) && legacy.finish(slot) && !legacy.confirms(1,2));
}

int main() {
    assert(!rn_dcn_scanout::holdLastFrame(false, 1));
    assert(!rn_dcn_scanout::holdLastFrame(true, 0));
    assert(!rn_dcn_scanout::holdLastFrame(true, 4));
    for (uint32_t target = 1; target <= 3; ++target)
        assert(rn_dcn_scanout::holdLastFrame(true, target));
    twoSlots();
    threeSlots();
    interleavedDestinations();
    asyncPendingFenceSlots();
    modeChangeBeforeFinish();
    retiredFrameWriters();
    cpuScanoutWait();
    supersededPendingFence();
    cpuScanoutSlotSelection();
    cpuWriterHandoff();
    confirmedCpuRepeats();
    cpuLayoutAndIntervals();
    rn_dcn_scanout::AsyncHealth health;
    // A few startup misses should not affect the next measurement window.
    for (unsigned i = 0; i < 32; i++) assert(!health.shouldFallBack(i >= 15));
    for (unsigned i = 0; i < 31; i++) assert(!health.shouldFallBack(i < 16));
    assert(health.shouldFallBack(false));
    // Recovery requires 64 consecutive clean presentations; a miss resets the streak.
    for (unsigned i = 0; i < 40; i++) assert(!health.shouldRecover(true));
    assert(!health.shouldRecover(false));
    for (unsigned i = 0; i < 63; i++) assert(!health.shouldRecover(true));
    assert(health.shouldRecover(true));
    // Subsequent fallback backs off recovery threshold to 128 clean presentations.
    for (unsigned i = 0; i < 31; i++) assert(!health.shouldFallBack(false));
    assert(health.shouldFallBack(false));
    for (unsigned i = 0; i < 127; i++) assert(!health.shouldRecover(true));
    assert(health.shouldRecover(true));
    // Explicit reset (e.g. after a live modeset) restores initial 64-frame recovery streak.
    health.reset();
    for (unsigned i = 0; i < 63; i++) assert(!health.shouldRecover(true));
    assert(health.shouldRecover(true));
    using rn_dcn_scanout::nextVBlankDeadline;
    assert(nextVBlankDeadline(100, 0, 16, 1, 2) == 101);
    assert(nextVBlankDeadline(100, 100, 16, 1, 2) == 117);
    assert(nextVBlankDeadline(100, 100, 16, 15, 2) == 115);
    assert(nextVBlankDeadline(100, 98, 16, 10, 2) == 112);
    assert(nextVBlankDeadline(112, 100, 16, 0, 2) == 128);
    assert(nextVBlankDeadline(120, 100, 16, 0, 2) == 136);
    using rn_dcn_scanout::isFullSurfaceDirectEligible;
    using rn_dcn_scanout::validAcquireDims;
    assert(isFullSurfaceDirectEligible(1920, 1080, 0, 0, 1920, 1080, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(1920, 1080, 1, 0, 1919, 1080, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(1920, 1080, 0, 0, 1920, 720, 1920, 1080));
    assert(isFullSurfaceDirectEligible(3200, 1800, 0, 0, 3200, 1800, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(8192, 4320, 0, 0, 1920, 1080, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(3840, 2160, 100, 0, 3740, 2160, 1920, 1080));
    assert(!isFullSurfaceDirectEligible(0, 1080, 0, 0, 0, 1080, 1920, 1080));
    assert(validAcquireDims(1920, 1080));
    assert(validAcquireDims(3200, 1800));
    assert(validAcquireDims(7680, 4320));
    assert(!validAcquireDims(32, 32));
    assert(!validAcquireDims(20000, 1080));
    std::puts("DCN scanout queue: destination, seed, exclusive slot, GPU completion and stale lease checks passed");
}
