// SPDX-License-Identifier: BSD-3-Clause
// Included after IOAccelRedNaviClient. Host tests substitute lock and timer
// primitives so every branch runs the same release and reacquisition code.
#include "rn_wait_policy.h"

// Waits one bounded step according to the hybrid wait policy, releasing `lock`
// while spinning or sleeping so other threads on this connection can submit,
// map, or create objects concurrently. Caller holds `lock`; `lock` is held on
// return. Submit and syncobj waits pass the selector's share-lock state
// so it can be refreshed after every interval without the client lock.
IOReturn IOAccelRedNaviClient::waitStep(uint64_t startNs, uint64_t timeoutNs, CompletionWait *irq,
                                       bool *shareHeld, bool noSpin) {
    if (irq) irq->wokeByEop = false;
    if (closing) return kIOReturnAborted;
    const uint64_t now = rn_now_ns();
    const uint64_t elapsed = now >= startNs ? (now - startNs) : 0;
    const rn_wait::Step step = rn_wait::nextStep(elapsed, timeoutNs, gpuOwner->fastWaitEnabled);
    if (step.action == rn_wait::Action::DoneTimeout) return kIOReturnTimeout;
    activeWaits++;
    if (shareHeld && *shareHeld) IOLockUnlock(gpuOwner->shareLock);
    if (irq && irq->armed) {
        IOLock *irqLock = gpuOwner->navi33IrqLock;
        IOLockLock(irqLock);
        IOLockUnlock(lock);
        if (irq->wakeSeen == gpuOwner->irqWakeGen) {
            const uint64_t remaining = timeoutNs - elapsed;
            const uint32_t ns = remaining < 10000000ull ? static_cast<uint32_t>(remaining) : 10000000u;
            AbsoluteTime deadline = 0;
            clock_interval_to_deadline(ns, 1u, &deadline);
            IOLockSleepDeadline(irqLock, &gpuOwner->irqWakeGen, deadline, THREAD_UNINT);
        }
        irq->wokeByEop = irq->eopSeen != gpuOwner->deliveredEops;
        irq->eopSeen = gpuOwner->deliveredEops;
        irq->wakeSeen = gpuOwner->irqWakeGen;
        IOLockUnlock(irqLock);
        IOLockLock(lock);
    } else if (step.action == rn_wait::Action::SpinUs && !noSpin) {
        IOLockUnlock(lock);
        IODelay(step.durationUs);
        IOLockLock(lock);
    } else if (step.action == rn_wait::Action::SleepUs || step.action == rn_wait::Action::SpinUs) {
        const uint64_t remUs = ((timeoutNs - elapsed) + 999ull) / 1000ull;
        uint32_t sleepUs = (step.action == rn_wait::Action::SpinUs) ? rn_wait::kSubMsStepUs : step.durationUs;
        if (remUs < sleepUs) sleepUs = remUs ? static_cast<uint32_t>(remUs) : 1u;
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(sleepUs, 1000u, &deadline);
        IOLockSleepDeadline(lock, &waitEvent, deadline, THREAD_UNINT);
    } else if (gpuOwner->fastWaitEnabled) {
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(step.durationUs, 1000u, &deadline);
        IOLockSleepDeadline(lock, &waitEvent, deadline, THREAD_UNINT);
    } else {
        IOLockUnlock(lock);
        IOSleep(1);
        IOLockLock(lock);
    }
    // Another thread may have exported a local syncobj or imported a
    // foreign fence while we slept. Always resume in client then share
    // order before any sync table lookup, including timeout handling.
    if (shareHeld) {
        *shareHeld = gpuOwner->shareEnabled && clientUsesSharedSync();
        if (*shareHeld) IOLockLock(gpuOwner->shareLock);
    }
    activeWaits--;
    if (closing) {
        if (activeWaits == 0) IOLockWakeup(lock, &activeWaits, false);
        return kIOReturnAborted;
    }
    return kIOReturnSuccess;
}
