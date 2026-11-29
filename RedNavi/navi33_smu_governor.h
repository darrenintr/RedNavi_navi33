// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_SMU_GOVERNOR_H
#define REDNAVI_NAVI33_SMU_GOVERNOR_H

// Host-portable dynamic GFXCLK soft-max governor for Navi 33 SMU 13.0.7.
// Scales GFXCLK soft-max up rapidly on GPU submission load and steps down
// conservatively with projected-load anti-oscillation hysteresis so desktop
// compositing stays responsive while idle/light periods remain cool and quiet.

#include <stddef.h>
#include <stdint.h>

namespace rn_navi33 {
namespace smu_governor {

constexpr uint32_t kTickMs = 250u;
constexpr uint32_t kMaxTiers = 6u;
constexpr uint32_t kDefaultHwMinMhz = 255u;
constexpr uint32_t kDefaultHwMaxMhz = 2900u;
constexpr uint32_t kDefaultFloorMhz = 300u;

// Upward scaling thresholds (% GPU busy duty cycle in tick window).
constexpr uint32_t kJumpMaxBusyPct = 88u;
constexpr uint32_t kStepUpTwoBusyPct = 72u;
constexpr uint32_t kStepUpOneBusyPct = 55u;

// Downward anti-oscillation and hot-zone hysteresis thresholds.
constexpr uint32_t kDownThresholdPct = 38u;
constexpr uint32_t kDownProjectedMaxPct = 50u;
constexpr uint32_t kDownHoldTicks = 6u;
constexpr uint32_t kHotDownHoldTicks = 3u;
constexpr uint32_t kIdleFastDownTicks = 4u;
constexpr uint32_t kHotTierMhz = 1900u;
constexpr uint32_t kHotUpHoldTicks = 2u;

struct Config {
    bool startEnabled = false;
    uint32_t hwMinMhz = kDefaultHwMinMhz;
    uint32_t hwMaxMhz = kDefaultHwMaxMhz;
    uint32_t floorMhz = kDefaultFloorMhz;
    uint32_t ceilMhz = 0u; // 0 = hwMaxMhz
};

struct Sample {
    uint64_t dtNs = 0u;
    uint64_t busyNs = 0u;
    uint32_t submits = 0u;
    uint32_t eops = 0u;
    uint64_t submitDwords = 0u;
};

struct State {
    bool initialized = false;
    bool enabled = false;
    bool softMinSynced = false;

    uint32_t hwMinMhz = kDefaultHwMinMhz;
    uint32_t hwMaxMhz = kDefaultHwMaxMhz;
    uint32_t floorMhz = kDefaultFloorMhz;
    uint32_t ceilMhz = kDefaultHwMaxMhz;

    uint32_t tiers[kMaxTiers]{};
    uint32_t tierCount = 0u;
    uint32_t currentTier = 0u;

    uint32_t appliedMaxMhz = 0u;
    uint32_t lastTargetMhz = 0u;
    uint32_t lastBusyPct = 0u;
    uint32_t lastSubmits = 0u;
    uint32_t lastEops = 0u;
    uint64_t lastDwords = 0u;

    uint32_t downHoldCount = 0u;
    uint32_t idleCount = 0u;
    uint32_t hotUpHoldCount = 0u;
    uint32_t transitions = 0u;
    uint32_t smuErrors = 0u;
};

struct Decision {
    bool shouldApply = false;
    bool syncSoftMin = false;
    uint32_t targetMinMhz = 0u;
    uint32_t targetMaxMhz = 0u;
    uint32_t newTier = 0u;
    uint32_t busyPct = 0u;
};

namespace detail {

inline uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

inline void buildTierTable(State &s, uint32_t reqFloorMhz, uint32_t reqCeilMhz) {
    const uint32_t floorRaw = (reqFloorMhz != 0u) ? reqFloorMhz : kDefaultFloorMhz;
    const uint32_t ceilRaw = (reqCeilMhz != 0u) ? reqCeilMhz : s.hwMaxMhz;

    s.floorMhz = clampU32(floorRaw, s.hwMinMhz, s.hwMaxMhz);
    s.ceilMhz = clampU32(ceilRaw, s.hwMinMhz, s.hwMaxMhz);
    if (s.ceilMhz < s.floorMhz) s.ceilMhz = s.floorMhz;

    static constexpr uint32_t kDefaultTiers[kMaxTiers] = {
        300u, 600u, 1000u, 1500u, 2100u, 2900u
    };

    uint32_t count = 0u;
    s.tiers[count++] = s.floorMhz;
    if (s.ceilMhz > s.floorMhz) {
        for (uint32_t i = 0u; i < kMaxTiers; ++i) {
            const uint32_t cand = kDefaultTiers[i];
            if (cand <= s.floorMhz || cand >= s.ceilMhz) continue;
            if (count + 1u >= kMaxTiers) break;
            s.tiers[count++] = cand;
        }
        s.tiers[count++] = s.ceilMhz;
    }
    s.tierCount = count;
}

inline uint32_t computeBusyPct(const Sample &sample) {
    const uint64_t dtUs = sample.dtNs / 1000ull;
    uint32_t busyPct = 0u;
    if (dtUs > 0ull) {
        uint64_t busyUs = sample.busyNs / 1000ull;
        if (busyUs > dtUs) busyUs = dtUs;
        busyPct = static_cast<uint32_t>((busyUs * 100ull) / dtUs);
        if (busyPct > 100u) busyPct = 100u;
    }
    // Fallback heuristic only when EOP interrupts are unavailable/quiet while work was submitted.
    if (sample.submits > 0u && sample.eops == 0u && busyPct == 0u) {
        if (sample.submitDwords >= 40000ull) return 90u;
        if (sample.submitDwords >= 12000ull) return 60u;
        if (sample.submitDwords >= 2000ull) return 30u;
    }
    return busyPct;
}

} // namespace detail

/** Initialize governor state and sorted GFXCLK frequency tier table. */
inline void init(State &s, const Config &cfg) {
    s = State{};
    const uint32_t hwMin = (cfg.hwMinMhz >= 200u && cfg.hwMinMhz <= 3200u)
        ? cfg.hwMinMhz
        : kDefaultHwMinMhz;
    const uint32_t hwMax = (cfg.hwMaxMhz >= hwMin && cfg.hwMaxMhz <= 3200u)
        ? cfg.hwMaxMhz
        : ((kDefaultHwMaxMhz >= hwMin) ? kDefaultHwMaxMhz : hwMin);
    s.hwMinMhz = hwMin;
    s.hwMaxMhz = hwMax;

    detail::buildTierTable(s, cfg.floorMhz, cfg.ceilMhz);
    s.currentTier = (s.tierCount > 1u) ? 1u : 0u;
    s.lastTargetMhz = s.tiers[s.currentTier];
    s.enabled = cfg.startEnabled;
    s.softMinSynced = false;
    s.initialized = true;
}

/** Update governor enable state and optionally adjust floor/ceiling MHz (0 keeps existing). */
inline void configure(State &s, bool enable, uint32_t reqFloorMhz, uint32_t reqCeilMhz) {
    if (!s.initialized) {
        Config cfg{};
        cfg.startEnabled = enable;
        cfg.floorMhz = reqFloorMhz;
        cfg.ceilMhz = reqCeilMhz;
        init(s, cfg);
        return;
    }

    s.enabled = enable;
    if (reqFloorMhz != 0u || reqCeilMhz != 0u) {
        const uint32_t nextFloor = (reqFloorMhz != 0u) ? reqFloorMhz : s.floorMhz;
        const uint32_t nextCeil = (reqCeilMhz != 0u) ? reqCeilMhz : s.ceilMhz;
        detail::buildTierTable(s, nextFloor, nextCeil);
        if (s.currentTier >= s.tierCount) s.currentTier = s.tierCount - 1u;
    }
    if (enable) {
        s.downHoldCount = 0u;
        s.idleCount = 0u;
        s.hotUpHoldCount = 0u;
        s.softMinSynced = false;
        if (s.currentTier >= s.tierCount) s.currentTier = s.tierCount - 1u;
        s.lastTargetMhz = s.tiers[s.currentTier];
    }
}

/** Advance one governor control tick and return whether SMU soft limits should change. */
inline Decision step(State &s, const Sample &sample) {
    Decision d{};
    if (!s.initialized || !s.enabled || s.tierCount == 0u) {
        return d;
    }

    const uint32_t busyPct = detail::computeBusyPct(sample);
    uint32_t currTier = s.currentTier;
    if (currTier >= s.tierCount) currTier = s.tierCount - 1u;

    uint32_t proposedTier = currTier;
    if (busyPct >= kJumpMaxBusyPct) {
        proposedTier = s.tierCount - 1u;
    } else if (busyPct >= kStepUpTwoBusyPct) {
        proposedTier = (currTier + 2u < s.tierCount) ? (currTier + 2u) : (s.tierCount - 1u);
    } else if (busyPct >= kStepUpOneBusyPct) {
        proposedTier = (currTier + 1u < s.tierCount) ? (currTier + 1u) : (s.tierCount - 1u);
    }

    uint32_t nextTier = currTier;
    if (proposedTier > currTier) {
        s.downHoldCount = 0u;
        s.idleCount = 0u;
        if (s.tiers[currTier] < kHotTierMhz && s.tiers[proposedTier] >= kHotTierMhz) {
            s.hotUpHoldCount++;
            if (s.hotUpHoldCount < kHotUpHoldTicks) {
                uint32_t safeTier = currTier;
                for (uint32_t t = currTier; t < proposedTier; ++t) {
                    if (s.tiers[t] < kHotTierMhz) safeTier = t;
                    else break;
                }
                nextTier = safeTier;
            } else {
                nextTier = proposedTier;
                s.hotUpHoldCount = 0u;
            }
        } else {
            nextTier = proposedTier;
            s.hotUpHoldCount = 0u;
        }
    } else {
        s.hotUpHoldCount = 0u;
        if (sample.submits == 0u && busyPct == 0u) {
            s.idleCount++;
            s.downHoldCount++;
        } else {
            s.idleCount = 0u;
            if (busyPct <= kDownThresholdPct && nextTier > 0u) {
                const uint32_t currMhz = s.tiers[nextTier];
                const uint32_t lowerMhz = s.tiers[nextTier - 1u];
                const uint32_t projectedPct = (lowerMhz > 0u)
                    ? static_cast<uint32_t>((static_cast<uint64_t>(busyPct) * currMhz) / lowerMhz)
                    : 100u;
                if (projectedPct <= kDownProjectedMaxPct) {
                    s.downHoldCount++;
                } else {
                    s.downHoldCount = 0u;
                }
            } else {
                s.downHoldCount = 0u;
            }
        }

        const uint32_t holdRequired = (s.tiers[nextTier] >= kHotTierMhz)
            ? kHotDownHoldTicks
            : kDownHoldTicks;
        if (nextTier > 0u &&
            (s.idleCount >= kIdleFastDownTicks || s.downHoldCount >= holdRequired)) {
            nextTier--;
            s.downHoldCount = 0u;
            s.idleCount = 0u;
        }
    }

    s.currentTier = nextTier;
    s.lastBusyPct = busyPct;
    s.lastSubmits = sample.submits;
    s.lastEops = sample.eops;
    s.lastDwords = sample.submitDwords;
    const uint32_t targetMax = s.tiers[nextTier];
    s.lastTargetMhz = targetMax;

    d.newTier = nextTier;
    d.busyPct = busyPct;
    d.targetMinMhz = s.hwMinMhz;
    d.targetMaxMhz = targetMax;
    d.syncSoftMin = !s.softMinSynced;
    d.shouldApply = d.syncSoftMin || (targetMax != s.appliedMaxMhz);
    return d;
}

/** Record outcome of an SMU DPM apply call so redundant mailbox traffic is avoided. */
inline void recordApplyResult(State &s, bool ok, uint32_t appliedMaxMhz, bool syncedSoftMin) {
    if (ok) {
        if (s.appliedMaxMhz != 0u && s.appliedMaxMhz != appliedMaxMhz) {
            s.transitions++;
        }
        s.appliedMaxMhz = appliedMaxMhz;
        if (syncedSoftMin) s.softMinSynced = true;
    } else {
        s.smuErrors++;
    }
}

} // namespace smu_governor
} // namespace rn_navi33

#endif
