// The policy of a queue that stopped making progress: the Navi 32 reset does
// not exist on Navi 33, and the numbers that did not run have to be
// reported. Pure logic, no card, no kernel.
#include "rn_queue_hang_policy.h"
#include "rn_wait_policy.h"
#include <cassert>
using namespace rn_queue_hang;

int main() {
    // Navi 32: the reset exists, so it is used.
    const Decision n32 = inspect({Card::Navi32});
    assert(n32.action == Action::ResetSdmaQueue);
    assert(n32.mayResetHardware);
    assert(!n32.mustReportLost);

    // Navi 33: the queue belongs to the MES. The Navi 32 SDMA reset must not
    // run there; the queue has a reset of its own (the scheduler takes it
    // away and maps it again), and the work that was queued did not run, so
    // the caller has to say so.
    const Decision n33 = inspect({Card::Navi33});
    assert(n33.action == Action::ResetMesQueue);
    assert(n33.mayResetHardware);
    assert(n33.mustReportLost);

    // A card that is not known to be Navi 33 keeps the Navi 32 reset: the
    // rule is fail-safe towards the path that exists.
    const Decision fallback = inspect({});
    assert(fallback.action == Action::ResetSdmaQueue);
    assert(fallback.mayResetHardware);
    assert(!fallback.mustReportLost);

    // The compute queue: the fence was stuck at 3, the connection had
    // submitted up to 5, so the numbers 4 and 5 did not run.
    const LostRange c = lostRange(3, 5, false);
    assert(c.from == 4);
    assert(c.to == 5);
    assert(c.fence == 5);
    assert(countLost(c) == 2);

    // Nothing was lost: the fence already stands at the last submitted
    // number, so the range is empty.
    const LostRange none = lostRange(5, 5, false);
    assert(none.from == 6);
    assert(none.to == 5);
    assert(none.fence == 5);
    assert(countLost(none) == 0);

    // The graphics queue: its numbers carry bit 31.
    const LostRange g = lostRange(0x80000003u, 0x80000005u, true);
    assert(g.from == 0x80000004u);
    assert(g.to == 0x80000005u);
    assert(g.fence == 0x80000005u);
    assert(countLost(g) == 2);

    // The counter wraps at 2^31: the number after the last one is 1 again,
    // and the range still says which numbers did not run.
    const LostRange w = lostRange(0x7fffffffu, 1, false);
    assert(w.from == 0);
    assert(w.to == 1);
    assert(w.fence == 1);
    assert(countLost(w) == 2);

    // Hybrid fence wait policy (rn_wait_policy.h):
    // 1. Zero timeout always returns DoneTimeout immediately.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(0, 0, true);
        assert(s0.action == rn_wait::Action::DoneTimeout && s0.durationUs == 0);
        const rn_wait::Step s1 = rn_wait::nextStep(0, 0, false);
        assert(s1.action == rn_wait::Action::DoneTimeout && s1.durationUs == 0);
    }
    // 2. fastWait=false reverts to 1 ms steps until elapsedNs >= timeoutNs.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(0, 5000000ull, false);
        assert(s0.action == rn_wait::Action::SleepMs1 && s0.durationUs == rn_wait::kFallbackStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(100000ull, 5000000ull, false);
        assert(s1.action == rn_wait::Action::SleepMs1);
        const rn_wait::Step s2 = rn_wait::nextStep(5000000ull, 5000000ull, false);
        assert(s2.action == rn_wait::Action::DoneTimeout);
    }
    // 3. fastWait=true: 0..kSpinCutoffNs spins in 10 us bursts, clamped to remaining time.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(0, 10000000ull, true);
        assert(s0.action == rn_wait::Action::SpinUs && s0.durationUs == rn_wait::kSpinStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(rn_wait::kSpinCutoffNs - 1ull, 10000000ull, true);
        assert(s1.action == rn_wait::Action::SpinUs && s1.durationUs == rn_wait::kSpinStepUs);
        // Sub-10us remaining time clamps the spin duration.
        const rn_wait::Step s2 = rn_wait::nextStep(5000ull, 8500ull, true);
        assert(s2.action == rn_wait::Action::SpinUs && s2.durationUs == 4u);
    }
    // 4. fastWait=true: kSpinCutoffNs..kSubMsCutoffNs uses sub-ms sleep steps, clamped to remaining time.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(rn_wait::kSpinCutoffNs, 10000000ull, true);
        assert(s0.action == rn_wait::Action::SleepUs && s0.durationUs == rn_wait::kSubMsStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(rn_wait::kSubMsCutoffNs - 1ull, rn_wait::kSubMsCutoffNs + 2000000ull, true);
        assert(s1.action == rn_wait::Action::SleepUs && s1.durationUs == rn_wait::kSubMsStepUs);
        const rn_wait::Step s2 = rn_wait::nextStep(rn_wait::kSpinCutoffNs + 100000ull, rn_wait::kSpinCutoffNs + 150000ull, true);
        assert(s2.action == rn_wait::Action::SleepUs && s2.durationUs == 50u);
    }
    // 5. fastWait=true: >= kSubMsCutoffNs falls back to 1 ms sleeps until timeout.
    {
        const rn_wait::Step s0 = rn_wait::nextStep(rn_wait::kSubMsCutoffNs, 10000000ull, true);
        assert(s0.action == rn_wait::Action::SleepMs1 && s0.durationUs == rn_wait::kFallbackStepUs);
        const rn_wait::Step s1 = rn_wait::nextStep(10000000ull, 10000000ull, true);
        assert(s1.action == rn_wait::Action::DoneTimeout && s1.durationUs == 0);
        const rn_wait::Step s2 = rn_wait::nextStep(12000000ull, 10000000ull, true);
        assert(s2.action == rn_wait::Action::DoneTimeout && s2.durationUs == 0);
    }

    return 0;
}
