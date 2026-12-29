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
static unsigned waits, closeWakes;
static bool shared, nextShared, closeDuringWait, wakeOnUnlock;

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
    if (l == &clientLock) assert(!shareLock.held && !irqLock.held);
    if (l == &shareLock) assert(clientLock.held && !irqLock.held);
    l->held = true;
}
static void IOLockUnlock(IOLock *l) {
    assert(l->held);
    if (l == &clientLock) assert(!shareLock.held);
    l->held = false;
    if (l == &shareLock && wakeOnUnlock) ++owner.irqWakeGen;
}
static void IOLockWakeup(IOLock *l, void *event, bool) {
    assert(l->held && event == &client.activeWaits && !client.activeWaits);
    ++closeWakes;
}
static void clock_interval_to_deadline(uint32_t n, uint32_t unit, AbsoluteTime *d) {
    *d = now + uint64_t(n) * unit;
}
static void interleave() {
    assert(!clientLock.held && !shareLock.held && !irqLock.held);
    assert(client.activeWaits == 1);
    ++waits;
    shared = nextShared;
    client.closing = closeDuringWait;
}
static void IODelay(unsigned) { interleave(); }
static void IOSleep(unsigned) { interleave(); }
static void IOLockSleepDeadline(IOLock *l, void *, AbsoluteTime deadline, int) {
    assert(deadline > now);
    IOLockUnlock(l);
    interleave();
    if (l == &irqLock) {
        ++owner.irqWakeGen;
        ++owner.deliveredEops;
    }
    IOLockLock(l);
}

#include "rn_client_wait.h"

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
        owner.fastWaitEnabled = mode.fast;
        owner.irqWakeGen = owner.deliveredEops = 0;
        client.closing = false;
        clientLock.held = true;
        shareLock.held = held;
        waits = closeWakes = 0;
        now = mode.elapsed;
        IOAccelRedNaviClient::CompletionWait irq {mode.irq};
        const int result = client.waitStep(0, timeout, &irq, syncWait ? &held : nullptr, mode.noSpin);
        assert(result == (closeDuringWait ? kIOReturnAborted : kIOReturnSuccess));
        assert(waits == 1 && closeWakes == unsigned(closeDuringWait));
        assert(clientLock.held && !irqLock.held && !client.activeWaits);
        assert(shareLock.held == held && held == (syncWait && nextShared));
        assert(irq.wokeByEop == mode.irq);
    }
    // A signal racing the share unlock and IRQ lock must prevent sleep.
    // A non-EOP signal updates the generation without taking EOP credit.
    bool held = shared = shareLock.held = true;
    wakeOnUnlock = true;
    client.closing = false;
    waits = 0;
    IOAccelRedNaviClient::CompletionWait irq {true};
    assert(client.waitStep(0, timeout, &irq, &held, false) == kIOReturnSuccess);
    assert(!waits && irq.wakeSeen == 1 && !irq.wokeByEop && !client.activeWaits);
    assert(clientLock.held && shareLock.held && held && !irqLock.held);
    // No lock was dropped on an immediate timeout or a closing client.
    assert(client.waitStep(0, 0, nullptr, &held, false) == kIOReturnTimeout);
    client.closing = true;
    assert(client.waitStep(0, timeout, nullptr, &held, false) == kIOReturnAborted);
    assert(!waits && clientLock.held && shareLock.held && held);
    std::puts("rn_client_wait_test: PASS");
}
