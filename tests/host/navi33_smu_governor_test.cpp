// Host unit tests for Navi 33 dynamic GFXCLK soft-max governor.
#include <assert.h>

#include "navi33_smu_governor.h"

namespace {

using namespace rn_navi33::smu_governor;

Sample makeSample(uint32_t busyPct, uint32_t submits = 1u, uint32_t eops = 1u, uint64_t dwords = 1000u) {
    Sample s{};
    s.dtNs = 250000000ull; // 250 ms
    s.busyNs = (s.dtNs * busyPct) / 100ull;
    s.submits = submits;
    s.eops = eops;
    s.submitDwords = dwords;
    return s;
}

void testTierTableAndClamping() {
    // 1. Default 500..2900 -> 6 tiers {500, 900, 1400, 1900, 2400, 2900}.
    State s1{};
    Config c1{};
    c1.startEnabled = true;
    init(s1, c1);
    assert(s1.initialized && s1.enabled);
    assert(s1.tierCount == 6u);
    assert(s1.tiers[0] == 500u && s1.tiers[1] == 900u && s1.tiers[2] == 1400u);
    assert(s1.tiers[3] == 1900u && s1.tiers[4] == 2400u && s1.tiers[5] == 2900u);
    assert(s1.currentTier == 1u && s1.lastTargetMhz == 900u);

    // 2. Full 255..2900 range clamps cleanly to kMaxTiers with ends 255 and 2900.
    State s2{};
    Config c2{};
    c2.floorMhz = 255u;
    c2.ceilMhz = 2900u;
    init(s2, c2);
    assert(s2.tierCount <= kMaxTiers && s2.tierCount >= 2u);
    assert(s2.tiers[0] == 255u && s2.tiers[s2.tierCount - 1u] == 2900u);

    // 3. Narrow 900..1500 range -> {900, 1400, 1500}.
    State s3{};
    Config c3{};
    c3.floorMhz = 900u;
    c3.ceilMhz = 1500u;
    init(s3, c3);
    assert(s3.tierCount == 3u);
    assert(s3.tiers[0] == 900u && s3.tiers[1] == 1400u && s3.tiers[2] == 1500u);

    // 4. Collapsed 1200..1200 -> single tier {1200}.
    State s4{};
    Config c4{};
    c4.floorMhz = 1200u;
    c4.ceilMhz = 1200u;
    init(s4, c4);
    assert(s4.tierCount == 1u && s4.tiers[0] == 1200u && s4.currentTier == 0u);
}

void testFastScaleUpAndJump() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);

    // Initial tick at light load keeps tier 1 (900 MHz) and requests initial soft-min sync.
    Decision d0 = step(s, makeSample(20u));
    assert(d0.shouldApply && d0.syncSoftMin && d0.targetMinMhz == 255u && d0.targetMaxMhz == 900u);
    recordApplyResult(s, true, d0.targetMaxMhz, d0.syncSoftMin);
    assert(s.transitions == 0u);

    // Steady tick emits shouldApply == false.
    Decision dSteady = step(s, makeSample(25u));
    assert(!dSteady.shouldApply);

    // >= 30% -> +1 tier (900 -> 1400).
    Decision dUp1 = step(s, makeSample(35u));
    assert(dUp1.shouldApply && !dUp1.syncSoftMin && dUp1.targetMaxMhz == 1400u && dUp1.newTier == 2u);
    recordApplyResult(s, true, dUp1.targetMaxMhz, dUp1.syncSoftMin);
    assert(s.transitions == 1u);

    // >= 70% -> jumps immediately to top tier (2900 MHz).
    Decision dJump = step(s, makeSample(75u));
    assert(dJump.shouldApply && dJump.targetMaxMhz == 2900u && dJump.newTier == 5u);
    recordApplyResult(s, true, dJump.targetMaxMhz, dJump.syncSoftMin);
    assert(s.transitions == 2u);

    // From floor 500 MHz, 50% steps +2 tiers to 1400 MHz.
    s.currentTier = 0u;
    s.appliedMaxMhz = 500u;
    Decision dUp2 = step(s, makeSample(50u));
    assert(dUp2.shouldApply && dUp2.newTier == 2u && dUp2.targetMaxMhz == 1400u);
}

void testAntiOscillationAndSmoothDownshift() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 900u, true);

    // Start at floor (500 MHz), ramp 50% -> +2 tiers -> 1400 MHz.
    s.currentTier = 0u;
    s.appliedMaxMhz = 500u;
    Decision dRamp = step(s, makeSample(50u));
    assert(dRamp.shouldApply && dRamp.targetMaxMhz == 1400u && dRamp.newTier == 2u);
    recordApplyResult(s, true, dRamp.targetMaxMhz, false);

    // At 1400 MHz, 18% busy projects to (18 * 1400) / 900 = 28% > 24% at 900 MHz:
    // governor must hold 1400 MHz rock-solid for 20 ticks without oscillating.
    for (int i = 0; i < 20; ++i) {
        Decision dHold = step(s, makeSample(18u));
        assert(!dHold.shouldApply && s.currentTier == 2u && dHold.targetMaxMhz == 1400u);
    }

    // At 12% busy, projected load is (12 * 1400) / 900 = 18% <= 24%:
    // needs kDownHoldTicks (6) consecutive low ticks to step down to 900 MHz.
    for (uint32_t i = 0u; i + 1u < kDownHoldTicks; ++i) {
        Decision dWait = step(s, makeSample(12u));
        assert(!dWait.shouldApply && s.currentTier == 2u);
    }
    Decision dDown1 = step(s, makeSample(12u));
    assert(dDown1.shouldApply && dDown1.newTier == 1u && dDown1.targetMaxMhz == 900u);
    recordApplyResult(s, true, dDown1.targetMaxMhz, false);

    // Zero submits & zero busy needs kIdleFastDownTicks (4) to step down to floor (500 MHz).
    for (uint32_t i = 0u; i + 1u < kIdleFastDownTicks; ++i) {
        Decision dIdle = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dIdle.shouldApply && s.currentTier == 1u);
    }
    Decision dFloor = step(s, makeSample(0u, 0u, 0u, 0u));
    assert(dFloor.shouldApply && dFloor.newTier == 0u && dFloor.targetMaxMhz == 500u);
    recordApplyResult(s, true, dFloor.targetMaxMhz, false);

    // Already at floor -> never goes below tier 0 and never emits redundant applies.
    for (int i = 0; i < 10; ++i) {
        Decision dAtFloor = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dAtFloor.shouldApply && s.currentTier == 0u);
    }
}

void testNonIrqFallbackAndLiveConfigure() {
    State s{};
    Config cfg{};
    cfg.startEnabled = false;
    init(s, cfg);

    // Disabled -> step is a no-op.
    Decision dOff = step(s, makeSample(90u));
    assert(!dOff.shouldApply);

    // Live enable + narrow range 500..1500.
    configure(s, true, 500u, 1500u);
    assert(s.enabled && s.floorMhz == 500u && s.ceilMhz == 1500u);

    // Non-IRQ fallback: submits > 0, eops == 0, busyNs == 0 uses dwords threshold.
    Sample nonIrq{};
    nonIrq.dtNs = 250000000ull;
    nonIrq.submits = 5u;
    nonIrq.eops = 0u;
    nonIrq.busyNs = 0u;
    nonIrq.submitDwords = 45000ull; // -> 75% -> jump to top tier (1500 MHz)
    Decision dFb = step(s, nonIrq);
    assert(dFb.busyPct == 75u && dFb.shouldApply && dFb.targetMaxMhz == 1500u);

    // Error tracking increments smuErrors and keeps softMinSynced clear until ok.
    recordApplyResult(s, false, 1500u, true);
    assert(s.smuErrors == 1u && !s.softMinSynced);
    recordApplyResult(s, true, 1500u, true);
    assert(s.softMinSynced && s.appliedMaxMhz == 1500u);
}

} // namespace

int main() {
    testTierTableAndClamping();
    testFastScaleUpAndJump();
    testAntiOscillationAndSmoothDownshift();
    testNonIrqFallbackAndLiveConfigure();
    return 0;
}
