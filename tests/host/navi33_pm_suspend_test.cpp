// SPDX-License-Identifier: BSD-3-Clause
// Host unit test for Navi 33 IOPowerManagement S3 suspend/resume and stop quiesce state machine.
#include "navi33_pm_suspend.h"

#include <cassert>
#include <cstdio>

int main() {
    using namespace rn_navi33::pm_suspend;

    StateMachine sm{};
    assert(sm.canAcceptSubmit());

    // Opt-in off: suspend transition is a no-op.
    assert(!sm.beginSuspend(false).acceptTransition);
    assert(sm.canAcceptSubmit());

    // Opt-in on: clean S3 suspend/resume cycle.
    const TransitionPlan sp = sm.beginSuspend(true);
    assert(sp.acceptTransition && sp.blockNewSubmits && sp.drainInFlightFences &&
           sp.disableDisplayIrqs && sp.stopQueues && sp.allowGfxOff);
    assert(!sm.canAcceptSubmit());
    sm.completeSuspend(true);
    assert(sm.phase == Phase::Suspended && sm.suspendCount == 1u && sm.uncleanDrains == 0u);

    const TransitionPlan rp = sm.beginResume();
    assert(rp.acceptTransition && rp.disallowGfxOff && rp.restoreDisplayState && rp.resumeSubmits);
    sm.completeResume();
    assert(sm.phase == Phase::Awake && sm.canAcceptSubmit() && sm.resumeCount == 1u);

    // Clean stop sequence.
    const TransitionPlan stopP = sm.beginStop(true);
    assert(stopP.acceptTransition && stopP.drainInFlightFences && stopP.sendPrepareMp1Unload);
    sm.completeStop(false);
    assert(sm.phase == Phase::Stopped && sm.uncleanDrains == 1u && !sm.canAcceptSubmit());

    std::puts("navi33_pm_suspend_test: ok");
    return 0;
}
