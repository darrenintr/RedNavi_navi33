// SPDX-License-Identifier: BSD-3-Clause
// Reproduce another selector changing the connection's sharing state while
// the wait has dropped its locks. No threads, IOService, or GPU required.
#include <cassert>
#include <cstdint>
#include <cstdio>

using IOReturn = int;
using AbsoluteTime = uint64_t;
enum { kIOReturnSuccess, kIOReturnAborted, kIOReturnTimeout, THREAD_UNINT };

struct IOLock { bool held = false; };
static IOLock clientLock, shareLock, irqLock;
static uint64_t now;
static unsigned waits, closeWakes, otherWaits;
static bool shared, nextShared, closeDuringWait, wakeOnUnlock, deliverEop;

struct Owner {
    bool shareEnabled = true, fastWaitEnabled = true;
    IOLock *shareLock = &::shareLock, *navi33IrqLock = &irqLock;
    uint32_t irqWakeGen = 0, deliveredEops = 0;
};

struct IOAccelRedNaviClient {
    struct CompletionWait {
        bool armed = false, wokeByEop = false;
        uint32_t eopSeen = 0, wakeSeen = 0;
    };
    Owner *gpuOwner;
    IOLock *lock = &clientLock;
    bool closing = false;
    uint32_t activeWaits = 0;
    uint8_t waitEvent = 0;
    bool clientUsesSharedSync() const {
        assert(clientLock.held && !shareLock.held && !irqLock.held);
        return shared;
    }
    IOReturn waitStep(uint64_t, uint64_t, CompletionWait *, bool *, bool);
};

static Owner owner;
static IOAccelRedNaviClient client {&owner};
static uint64_t rn_now_ns() { return now; }
static void IOLockLock(IOLock *l) {
    assert(!l->held);
    if (l == &clientLock) assert(!shareLock.held && !irqLock.held && client.activeWaits == otherWaits + 1);
    if (l == &shareLock) assert(clientLock.held && !irqLock.held);
    l->held = true;
}
static void IOLockUnlock(IOLock *l) {
    assert(l->held);
    if (l == &clientLock) assert(!shareLock.held && client.activeWaits == otherWaits + 1);
    l->held = false;
    if (l == &shareLock && wakeOnUnlock) ++owner.irqWakeGen;
}
static void IOLockWakeup(IOLock *l, void *event, bool oneThread) {
    assert(l == &clientLock && l->held && client.closing && !oneThread);
    assert(event == &client.activeWaits && !client.activeWaits);
    ++closeWakes;
}
static void clock_interval_to_deadline(uint32_t n, uint32_t unit, AbsoluteTime *d) {
    *d = now + uint64_t(n) * unit;
}
static void interleave() {
    assert(!clientLock.held && !shareLock.held && !irqLock.held);
    assert(client.activeWaits == otherWaits + 1);
    ++waits;
    shared = nextShared;
    client.closing = closeDuringWait;
}
static void IODelay(unsigned) { interleave(); }
static void IOSleep(unsigned) { interleave(); }
static void IOLockSleepDeadline(IOLock *l, void *event, AbsoluteTime deadline, int mode) {
    assert(deadline > now && mode == THREAD_UNINT);
    assert((l == &clientLock && event == &client.waitEvent) ||
           (l == &irqLock && event == &owner.irqWakeGen));
    IOLockUnlock(l);
    interleave();
    now = deadline;
    if (l == &irqLock) {
        ++owner.irqWakeGen;
        if (deliverEop) ++owner.deliveredEops;
    }
    IOLockLock(l);
}

#include "rn_client_wait.h"

static void resetWait(uint64_t time, bool held, unsigned others = 0) {
    owner = {};
    client.closing = false;
    client.activeWaits = otherWaits = others;
    clientLock.held = true;
    shareLock.held = held;
    wakeOnUnlock = false;
    deliverEop = true;
    waits = closeWakes = 0;
    now = time;
}

// Reuse the selector's lock flag and IRQ snapshot through three changes of
// sharing state. The last interval has only 25 us left on the original clock.
static void repeatedWait(bool armed, bool close, unsigned others = 0) {
    constexpr uint64_t start = 50000000;
    const uint64_t slice = armed ? 10000000 : 100000;
    const uint64_t timeout = 2 * slice + 25000;
    bool held = shared = !armed;
    resetWait(start, held, others);
    IOAccelRedNaviClient::CompletionWait irq {armed};
    for (unsigned i = 1; i <= 3; ++i) {
        nextShared = !shared;
        deliverEop = i != 2; // The middle IRQ wake is a syncobj signal alone.
        closeDuringWait = close && i == 3;
        const int result = client.waitStep(start, timeout, &irq, &held, !armed);
        assert(result == (closeDuringWait ? kIOReturnAborted : kIOReturnSuccess));
        assert(now == start + (i == 3 ? timeout : i * slice));
        assert(waits == i && closeWakes == unsigned(closeDuringWait && !others));
        assert(clientLock.held && !irqLock.held && client.activeWaits == others);
        assert(held == nextShared && shareLock.held == held);
        assert(irq.wokeByEop == (armed && deliverEop));
        assert(irq.wakeSeen == (armed ? i : 0) && irq.eopSeen == owner.deliveredEops);
    }
    if (!close) {
        assert(client.waitStep(start, timeout, &irq, &held, !armed) == kIOReturnTimeout);
        assert(!irq.wokeByEop && waits == 3 && !closeWakes && client.activeWaits == others);
        assert(clientLock.held && !irqLock.held && held == shared && shareLock.held == held);
    }
}

int main() {
    constexpr uint64_t timeout = 20000000;
    struct Mode { uint64_t elapsed; bool fast, irq, noSpin; };
    constexpr Mode modes[] = {
        {0, true, true, false}, {0, true, false, false}, {0, true, false, true},
        {1000000, true, false, false}, {9000000, true, false, false}, {0, false, false, false},
    };
    for (auto mode : modes) for (unsigned state = 0; state < 16; ++state) {
        bool held = shared = state & 1;
        nextShared = state & 2;
        closeDuringWait = state & 4;
        const bool syncWait = state & 8;
        if (!syncWait) held = false; // BO or sequence wait never holds the sharing lock
        resetWait(mode.elapsed, held);
        owner.fastWaitEnabled = mode.fast;
        IOAccelRedNaviClient::CompletionWait irq {mode.irq};
        const int result = client.waitStep(0, timeout, &irq, syncWait ? &held : nullptr, mode.noSpin);
        assert(result == (closeDuringWait ? kIOReturnAborted : kIOReturnSuccess));
        assert(waits == 1 && closeWakes == unsigned(closeDuringWait));
        assert(clientLock.held && !irqLock.held && !client.activeWaits);
        assert(shareLock.held == held && held == (syncWait && nextShared));
        assert(irq.wokeByEop == mode.irq);
    }
    repeatedWait(true, true, 1); // Another wait still keeps clientClose asleep.
    repeatedWait(true, true);
    repeatedWait(false, true);
    repeatedWait(true, false);
    repeatedWait(false, false);
    // A signal racing the share unlock and IRQ lock must prevent sleep.
    // A non-EOP signal updates the generation without taking EOP credit.
    bool held = shared = true;
    resetWait(0, held);
    wakeOnUnlock = true;
    IOAccelRedNaviClient::CompletionWait irq {true};
    assert(client.waitStep(0, timeout, &irq, &held, false) == kIOReturnSuccess);
    assert(!waits && irq.wakeSeen == 1 && !irq.wokeByEop && !client.activeWaits);
    assert(clientLock.held && shareLock.held && held && !irqLock.held);
    // No lock was dropped on an immediate timeout or a closing client.
    assert(client.waitStep(0, 0, nullptr, &held, false) == kIOReturnTimeout);
    client.closing = true;
    assert(client.waitStep(0, timeout, nullptr, &held, false) == kIOReturnAborted);
    assert(!waits && clientLock.held && shareLock.held && held);
    assert(owner.irqWakeGen == 1 && !closeWakes && !client.activeWaits && !irqLock.held);
    std::puts("rn_client_wait_test: PASS");
}
