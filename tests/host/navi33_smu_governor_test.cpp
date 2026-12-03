// Host unit tests for Navi 33 dynamic GFXCLK soft-max governor.
#include <assert.h>

#include "navi33_smu_governor.h"

namespace {

using namespace rn_navi33::smu_governor;

Sample makeSample(uint32_t busyPct, uint32_t submits = 1u, uint32_t eops = 1u,
                  uint64_t dwords = 1000u, uint32_t hotspotTempC = 0u) {
    Sample s{};
    s.dtNs = static_cast<uint64_t>(kTickMs) * 1000000ull; // 50 ms
    s.busyNs = (s.dtNs * busyPct) / 100ull;
    s.submits = submits;
    s.eops = eops;
    s.submitDwords = dwords;
    s.hotspotTempC = hotspotTempC;
    return s;
}

void testTierTableAndClamping() {
    // 1. Default 300..2900 -> 6 tiers {300, 600, 1000, 1500, 2100, 2900}.
    State s1{};
    Config c1{};
    c1.startEnabled = true;
    init(s1, c1);
    assert(s1.initialized && s1.enabled);
    assert(s1.tierCount == 6u);
    assert(s1.tiers[0] == 300u && s1.tiers[1] == 600u && s1.tiers[2] == 1000u);
    assert(s1.tiers[3] == 1500u && s1.tiers[4] == 2100u && s1.tiers[5] == 2900u);
    assert(s1.currentTier == 1u && s1.lastTargetMhz == 600u);

    // 2. Full 255..2900 range clamps cleanly to kMaxTiers with ends 255 and 2900.
    State s2{};
    Config c2{};
    c2.floorMhz = 255u;
    c2.ceilMhz = 2900u;
    init(s2, c2);
    assert(s2.tierCount <= kMaxTiers && s2.tierCount >= 2u);
    assert(s2.tiers[0] == 255u && s2.tiers[s2.tierCount - 1u] == 2900u);

    // 3. Narrow 900..1500 range -> {900, 1000, 1500}.
    State s3{};
    Config c3{};
    c3.floorMhz = 900u;
    c3.ceilMhz = 1500u;
    init(s3, c3);
    assert(s3.tierCount == 3u);
    assert(s3.tiers[0] == 900u && s3.tiers[1] == 1000u && s3.tiers[2] == 1500u);

    // 4. Collapsed 1200..1200 -> single tier {1200}.
    State s4{};
    Config c4{};
    c4.floorMhz = 1200u;
    c4.ceilMhz = 1200u;
    init(s4, c4);
    assert(s4.tierCount == 1u && s4.tiers[0] == 1200u && s4.currentTier == 0u);
}

void testFastScaleUpAndHotZoneDebounce() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);

    // Initial tick at light load keeps tier 1 (600 MHz) and requests initial soft-min sync.
    Decision d0 = step(s, makeSample(20u));
    assert(d0.shouldApply && d0.syncSoftMin && d0.targetMinMhz == 255u && d0.targetMaxMhz == 600u);
    recordApplyResult(s, true, d0.targetMaxMhz, d0.syncSoftMin);
    assert(s.transitions == 0u);

    // Steady desktop tiny-submit chatter (55%) stays below kStepUpOneBusyPct (65%).
    Decision dSteady = step(s, makeSample(55u));
    assert(!dSteady.shouldApply && s.currentTier == 1u);

    // >= 65% -> +1 tier (600 -> 1000) immediately in 1 tick and raises soft-min to 600 MHz.
    Decision dUp1 = step(s, makeSample(66u));
    assert(dUp1.shouldApply && dUp1.syncSoftMin && dUp1.targetMinMhz == 600u &&
           dUp1.targetMaxMhz == 1000u && dUp1.newTier == 2u);
    recordApplyResult(s, true, dUp1.targetMaxMhz, dUp1.syncSoftMin, dUp1.targetMinMhz);
    assert(s.transitions == 1u);

    // From floor 300 MHz, 78% steps +2 tiers to 1000 MHz in 1 tick.
    s.currentTier = 0u;
    s.appliedMaxMhz = 300u;
    s.appliedMinMhz = 255u;
    Decision dUp2 = step(s, makeSample(78u));
    assert(dUp2.shouldApply && dUp2.newTier == 2u && dUp2.targetMaxMhz == 1000u && dUp2.targetMinMhz == 600u);
    recordApplyResult(s, true, dUp2.targetMaxMhz, dUp2.syncSoftMin, dUp2.targetMinMhz);

    // 72% at 1500 MHz (< kHotUpBusyPct 80%) stays cool at 1500 MHz instead of climbing into hot tiers.
    s.currentTier = 3u;
    s.appliedMaxMhz = 1500u;
    s.appliedMinMhz = 1000u;
    for (int i = 0; i < 8; ++i) {
        Decision dCoolCap = step(s, makeSample(72u));
        assert(!dCoolCap.shouldApply && s.currentTier == 3u && s.hotUpHoldCount == 0u);
    }

    // >= 90% from 1000 MHz: tick 1 boosts immediately to 1500 MHz (< kHotTierMhz 1900),
    // and only enters 2900 MHz after kHotUpHoldTicks sustained >= 80% ticks.
    s.currentTier = 2u;
    s.appliedMaxMhz = 1000u;
    s.appliedMinMhz = 600u;
    Decision dJump1 = step(s, makeSample(92u));
    assert(dJump1.shouldApply && dJump1.newTier == 3u && dJump1.targetMaxMhz == 1500u && dJump1.targetMinMhz == 1000u);
    recordApplyResult(s, true, dJump1.targetMaxMhz, dJump1.syncSoftMin, dJump1.targetMinMhz);
    for (uint32_t i = 1u; i + 1u < kHotUpHoldTicks; ++i) {
        Decision dHold = step(s, makeSample(92u));
        assert(!dHold.shouldApply && s.currentTier == 3u);
    }
    Decision dJumpHot = step(s, makeSample(92u));
    assert(dJumpHot.shouldApply && dJumpHot.newTier == 5u && dJumpHot.targetMaxMhz == 2900u);
    recordApplyResult(s, true, dJumpHot.targetMaxMhz, dJumpHot.syncSoftMin, dJumpHot.targetMinMhz);

    // A brief spike followed by moderate load does NOT unlock >= 1900 MHz.
    s.currentTier = 3u;
    s.appliedMaxMhz = 1500u;
    s.appliedMinMhz = 1000u;
    Decision dSpike = step(s, makeSample(92u));
    assert(!dSpike.shouldApply && s.currentTier == 3u && s.hotUpHoldCount == 1u);
    Decision dCalm = step(s, makeSample(55u));
    assert(!dCalm.shouldApply && s.currentTier == 3u && s.hotUpHoldCount == 0u);
}

void testDesktopAnimationAntiRatchetAndSmoothDownshift() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true);

    // Regression: start trapped at tier 5 (2900 MHz) under sustained 55% desktop compositing.
    // Hot tiers must exit quickly without projected-load trapping.
    s.currentTier = 5u;
    s.appliedMaxMhz = 2900u;
    s.appliedMinMhz = 2100u;
    for (uint32_t i = 0u; i + 1u < kHotDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(55u));
        assert(!dw.shouldApply && s.currentTier == 5u);
    }
    Decision d4 = step(s, makeSample(55u));
    assert(d4.shouldApply && d4.newTier == 4u && d4.targetMaxMhz == 2100u && d4.targetMinMhz == 1500u);
    recordApplyResult(s, true, d4.targetMaxMhz, d4.syncSoftMin, d4.targetMinMhz);

    for (uint32_t i = 0u; i + 1u < kHotDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(55u));
        assert(!dw.shouldApply && s.currentTier == 4u);
    }
    Decision d3 = step(s, makeSample(55u));
    assert(d3.shouldApply && d3.newTier == 3u && d3.targetMaxMhz == 1500u && d3.targetMinMhz == 1000u);
    recordApplyResult(s, true, d3.targetMaxMhz, d3.syncSoftMin, d3.targetMinMhz);

    // At 1500 MHz with 55% busy, governor holds cleanly without ratcheting back up.
    for (int i = 0; i < 10; ++i) {
        Decision dHold = step(s, makeSample(55u));
        assert(!dHold.shouldApply && s.currentTier == 3u);
    }

    // At 36% busy: 1500 -> 1000 (projected 54% <= 62%) and 1000 -> 600 (projected 60% <= 62%).
    for (uint32_t i = 0u; i + 1u < kDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(36u));
        assert(!dw.shouldApply && s.currentTier == 3u);
    }
    Decision d2 = step(s, makeSample(36u));
    assert(d2.shouldApply && d2.newTier == 2u && d2.targetMaxMhz == 1000u && d2.targetMinMhz == 600u);
    recordApplyResult(s, true, d2.targetMaxMhz, d2.syncSoftMin, d2.targetMinMhz);

    for (uint32_t i = 0u; i + 1u < kDownHoldTicks; ++i) {
        Decision dw = step(s, makeSample(36u));
        assert(!dw.shouldApply && s.currentTier == 2u);
    }
    Decision d1 = step(s, makeSample(36u));
    assert(d1.shouldApply && d1.newTier == 1u && d1.targetMaxMhz == 600u && d1.targetMinMhz == 255u);
    recordApplyResult(s, true, d1.targetMaxMhz, d1.syncSoftMin, d1.targetMinMhz);

    // At 600 MHz with 36% busy, projected load at 300 MHz is 72% > 62%, holds smoothly at 600 MHz.
    for (int i = 0; i < 20; ++i) {
        Decision dHold600 = step(s, makeSample(36u));
        assert(!dHold600.shouldApply && s.currentTier == 1u && dHold600.targetMaxMhz == 600u);
    }

    // Zero submits & zero busy steps down in kIdleFastDownTicks to floor 300 MHz.
    for (uint32_t i = 0u; i + 1u < kIdleFastDownTicks; ++i) {
        Decision dIdle = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dIdle.shouldApply && s.currentTier == 1u);
    }
    Decision dFloor = step(s, makeSample(0u, 0u, 0u, 0u));
    assert(dFloor.shouldApply && dFloor.newTier == 0u && dFloor.targetMaxMhz == 300u && dFloor.targetMinMhz == 255u);
    recordApplyResult(s, true, dFloor.targetMaxMhz, dFloor.syncSoftMin, dFloor.targetMinMhz);

    // Already at floor -> never goes below tier 0 and never emits redundant applies.
    for (int i = 0; i < 10; ++i) {
        Decision dAtFloor = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dAtFloor.shouldApply && s.currentTier == 0u);
    }
}

void testAntiOscillationHold() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true, 255u);

    // At 1500 MHz (tier 3), 44% busy projects to (44 * 1500) / 1000 = 66% > 62% at 1000 MHz:
    // governor must hold 1500 MHz across 20 ticks without downshifting or oscillating.
    s.currentTier = 3u;
    s.appliedMaxMhz = 1500u;
    s.appliedMinMhz = 1000u;
    for (int i = 0; i < 20; ++i) {
        Decision dHold = step(s, makeSample(44u));
        assert(!dHold.shouldApply && s.currentTier == 3u && dHold.targetMaxMhz == 1500u);
    }
}

void testThermalProtection() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true, 255u);

    // Warm hotspot (>= 75 C) blocks entering hot tiers (>= 1900 MHz) even at 95% busy,
    // drops soft-min back to hwMinMhz (255), while still allowing cool tiers up to 1500 MHz.
    s.currentTier = 2u;
    s.appliedMaxMhz = 1000u;
    s.appliedMinMhz = 600u;
    Decision dCool = step(s, makeSample(95u, 1u, 1u, 1000u, 78u));
    assert(dCool.shouldApply && dCool.newTier == 3u && dCool.targetMaxMhz == 1500u && dCool.targetMinMhz == 255u);
    recordApplyResult(s, true, dCool.targetMaxMhz, dCool.syncSoftMin, dCool.targetMinMhz);
    for (int i = 0; i < 8; ++i) {
        Decision dBlocked = step(s, makeSample(95u, 1u, 1u, 1000u, 78u));
        assert(!dBlocked.shouldApply && s.currentTier == 3u);
    }

    // Hotspot >= 85 C at tier 5 (2900 MHz) steps down after kThermalHoldTicks even at 95% busy.
    s.currentTier = 5u;
    s.appliedMaxMhz = 2900u;
    s.appliedMinMhz = 255u;
    for (uint32_t i = 0u; i + 1u < kThermalHoldTicks; ++i) {
        Decision dWarn = step(s, makeSample(95u, 1u, 1u, 1000u, 86u));
        assert(!dWarn.shouldApply && s.currentTier == 5u);
    }
    Decision dWarnStep = step(s, makeSample(95u, 1u, 1u, 1000u, 86u));
    assert(dWarnStep.shouldApply && dWarnStep.newTier == 4u && dWarnStep.targetMaxMhz == 2100u && dWarnStep.targetMinMhz == 255u);
    recordApplyResult(s, true, dWarnStep.targetMaxMhz, dWarnStep.syncSoftMin, dWarnStep.targetMinMhz);

    // Emergency hotspot >= 92 C steps down immediately in 1 tick (2100 -> 1500).
    Decision dEmerg = step(s, makeSample(95u, 1u, 1u, 1000u, 96u));
    assert(dEmerg.shouldApply && dEmerg.newTier == 3u && dEmerg.targetMaxMhz == 1500u && dEmerg.targetMinMhz == 255u);
    recordApplyResult(s, true, dEmerg.targetMaxMhz, dEmerg.syncSoftMin, dEmerg.targetMinMhz);
}

void testNonIrqFallbackAndLiveConfigure() {
    State s{};
    Config cfg{};
    cfg.startEnabled = false;
    init(s, cfg);

    // Disabled -> step is a no-op.
    Decision dOff = step(s, makeSample(90u));
    assert(!dOff.shouldApply);

    // Live enable + narrow range 300..1500.
    configure(s, true, 300u, 1500u);
    assert(s.enabled && s.floorMhz == 300u && s.ceilMhz == 1500u);

    // Non-IRQ fallback: submits > 0, eops == 0, busyNs == 0 uses dwords threshold.
    Sample nonIrq{};
    nonIrq.dtNs = 250000000ull;
    nonIrq.submits = 5u;
    nonIrq.eops = 0u;
    nonIrq.busyNs = 0u;
    nonIrq.submitDwords = 45000ull; // -> 90% -> jump to top tier (1500 MHz < 1900)
    Decision dFb = step(s, nonIrq);
    assert(dFb.busyPct == 90u && dFb.shouldApply && dFb.targetMaxMhz == 1500u);

    // Error tracking increments smuErrors and keeps softMinSynced clear until ok.
    recordApplyResult(s, false, 1500u, true);
    assert(s.smuErrors == 1u && !s.softMinSynced);
    recordApplyResult(s, true, 1500u, true);
    assert(s.softMinSynced && s.appliedMaxMhz == 1500u);
}

void testInteractiveDesktopWakeupAndHold() {
    State s{};
    Config cfg{};
    cfg.startEnabled = true;
    init(s, cfg);
    recordApplyResult(s, true, 600u, true);

    // 1. From idle floor (300 MHz), a 36% busy tick immediately wakes to 1000 MHz (soft-min 600) in 1 tick (50 ms).
    s.currentTier = 0u;
    s.appliedMaxMhz = 300u;
    s.appliedMinMhz = 255u;
    Decision dWake = step(s, makeSample(36u, 1u, 1u));
    assert(dWake.shouldApply && dWake.newTier == 2u && dWake.targetMaxMhz == 1000u && dWake.targetMinMhz == 600u);
    recordApplyResult(s, true, dWake.targetMaxMhz, dWake.syncSoftMin, dWake.targetMinMhz);

    // 2. From 600 MHz, a continuous 100 Hz burst (5 submits/50ms, 20% busy) boosts to 1000 MHz
    //    immediately (soft-min 600) and holds 1000 MHz steadily without oscillating back to 600 MHz.
    s.currentTier = 1u;
    s.appliedMaxMhz = 600u;
    s.appliedMinMhz = 255u;
    Decision dBurst = step(s, makeSample(20u, 5u, 5u));
    assert(dBurst.shouldApply && dBurst.newTier == 2u && dBurst.targetMaxMhz == 1000u && dBurst.targetMinMhz == 600u);
    recordApplyResult(s, true, dBurst.targetMaxMhz, dBurst.syncSoftMin, dBurst.targetMinMhz);
    for (uint32_t i = 0u; i < kDownHoldTicks + 10u; ++i) {
        Decision dHold = step(s, makeSample(20u, 5u, 5u));
        assert(!dHold.shouldApply && s.currentTier == 2u && dHold.targetMaxMhz == 1000u && dHold.targetMinMhz == 600u);
    }

    // 3. Once the burst stops (idle), cools smoothly back to 600 MHz and drops soft-min to 255 MHz.
    for (uint32_t i = 0u; i + 1u < kIdleFastDownTicks; ++i) {
        Decision dIdle = step(s, makeSample(0u, 0u, 0u, 0u));
        assert(!dIdle.shouldApply && s.currentTier == 2u);
    }
    Decision dDown = step(s, makeSample(0u, 0u, 0u, 0u));
    assert(dDown.shouldApply && dDown.newTier == 1u && dDown.targetMaxMhz == 600u && dDown.targetMinMhz == 255u);
}

} // namespace

int main() {
    testTierTableAndClamping();
    testFastScaleUpAndHotZoneDebounce();
    testDesktopAnimationAntiRatchetAndSmoothDownshift();
    testAntiOscillationHold();
    testThermalProtection();
    testNonIrqFallbackAndLiveConfigure();
    testInteractiveDesktopWakeupAndHold();
    return 0;
}
