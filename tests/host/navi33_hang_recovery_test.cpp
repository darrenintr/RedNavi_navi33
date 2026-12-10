// SPDX-License-Identifier: BSD-3-Clause
// Host unit test for Navi 33 hang recovery policy, reset state, and storm guard.
#include "navi33_hang_recovery.h"
#include "rn_queue_hang_policy.h"

#include <cassert>
#include <cstdio>

int main() {
    using namespace rn_navi33::hang_recovery;

    // 1. Safe default on Navi 33 without opt-in remains ReportTimeout.
    assert(rn_queue_hang::inspect({rn_queue_hang::Card::Navi33, false}) == rn_queue_hang::Action::ReportTimeout);
    assert(rn_queue_hang::inspect({rn_queue_hang::Card::Navi33, true}) == rn_queue_hang::Action::ResetLegacyQueue);
    assert(rn_queue_hang::inspect({rn_queue_hang::Card::Navi32, false}) == rn_queue_hang::Action::ResetLegacyQueue);

    // 2. Plan selection per queue kind.
    assert(!planReset(QueueKind::Compute, false, true, true).allowed);
    const ResetPlan cp = planReset(QueueKind::Compute, true, true, false);
    assert(cp.allowed && cp.useMesReset && cp.untaintVmids && !cp.useVcnSoftReset);
    const ResetPlan vp = planReset(QueueKind::Vcn, true, true, true);
    assert(vp.allowed && vp.useVcnSoftReset && !vp.useMesReset && !vp.useSdmaReset && !vp.untaintVmids);
    assert(!planReset(QueueKind::Vcn, true, true, false).allowed);
    const ResetPlan sp = planReset(QueueKind::Sdma, true, true, false, true);
    assert(sp.allowed && sp.useSdmaReset && !sp.useMesReset && !sp.useVcnSoftReset && sp.untaintVmids);
    assert(!planReset(QueueKind::Sdma, true, true, false, false).allowed);

    // 3. Per-client guilty/innocent reset accounting & consume semantics.
    ClientResetState c{};
    c.recordReset(false, 1);
    assert(c.innocentCount == 1 && c.guiltyCount == 0);
    assert(c.consumeResetStatus() == kResetInnocent);
    assert(c.consumeResetStatus() == kResetNone);
    c.recordReset(true, 2);
    c.recordReset(false, 3); // guilty status is preserved over subsequent innocent reset until consumed
    assert(c.guiltyCount == 1 && c.innocentCount == 2);
    assert(c.consumeResetStatus() == kResetGuilty);

    // 4. Storm guard cooldown and hard wedge limit.
    StormGuard sg{};
    assert(sg.canAttempt(1000ull));
    sg.recordOutcome(false, 1000ull);
    assert(!sg.canAttempt(1000ull + 100ull * 1000000ull)); // within 500 ms cooldown
    assert(sg.canAttempt(1000ull + StormGuard::kCooldownNs));
    sg.recordOutcome(true, 1000ull + StormGuard::kCooldownNs);
    assert(sg.consecutiveFailures == 0 && sg.totalResets == 1);
    for (uint32_t i = 0; i < StormGuard::kMaxConsecutiveFailures; i++) {
        sg.recordOutcome(false, (i + 3ull) * StormGuard::kCooldownNs);
    }
    assert(sg.permanentlyWedged && !sg.canAttempt(100ull * StormGuard::kCooldownNs));

    // 5. Opt-in Mode1 / BACO ASIC fallback reset planning when MES reset fails.
    assert(!planAsicFallback(false, true, true, false).allowed);
    assert(!planAsicFallback(true, false, true, false).allowed);
    assert(!planAsicFallback(true, true, false, false).allowed);
    const AsicResetPlan m1 = planAsicFallback(true, true, true, false);
    assert(m1.allowed && m1.method == AsicResetMethod::Mode1 && m1.requiresReinit &&
           m1.smuEnterMsg == kSmuMsgMode1Reset && m1.smuExitMsg == 0u && m1.settleDelayMs == 500u);
    const AsicResetPlan baco = planAsicFallback(true, true, true, true);
    assert(baco.allowed && baco.method == AsicResetMethod::Baco && baco.requiresReinit &&
           baco.smuEnterMsg == kSmuMsgEnterBaco && baco.smuExitMsg == kSmuMsgExitBaco &&
           baco.settleDelayMs == 20u);

    std::puts("navi33_hang_recovery_test: ok");
    return 0;
}
