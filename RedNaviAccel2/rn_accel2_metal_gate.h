// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host-testable fail-closed Metal/accelerator readiness gate for Navi 33.
// Prevents CoreDisplay from asserting on Display.cpp:3228 (infinite WindowServer
// black-screen crash loop under persistent useMetal=1) when RedNaviProbe did
// not verify native compute queues (e.g., P4 built without RLC autoload, failed
// RLC/SMU/MES bring-up, or legacy rednavi_ladder33 boot-args).

#ifndef REDNAVI_RN_ACCEL2_METAL_GATE_H
#define REDNAVI_RN_ACCEL2_METAL_GATE_H

#include <stdint.h>

namespace rn_accel2 {

enum class MetalGateDecision : uint8_t {
    Allow = 0,
    AllowOverride = 1,
    WaitForProbe = 2,
    BlockProbeMissing = 3,
    BlockComputeMissing = 4,
    BlockComputeUnverified = 5,
    BlockQueueNotExposed = 6,
    BlockLegacyLadder33 = 7,
};

struct MetalGateInput {
    uint32_t pciDeviceId = 0;        // 0 if unknown/unreadable; 0x7480 for Navi 33
    bool p4BootArg = false;          // rednavi_navi33_unsafe_p4 == 1
    bool ladder33BootArg = false;    // rednavi_ladder33 != 0
    bool allowUnready = false;       // rednavi_accel2_allow_unready == 1 (explicit lab opt-in)
    bool inProbe = false;            // true in probe() (allows waiting for RedNaviProbe)
    bool probePresent = false;       // RedNaviProbe service currently registered
    bool computeDictPresent = false; // "navi33-native-compute" OSDictionary present
    uint32_t verified = 0;           // navi33-native-compute["verified"]
    uint32_t mayExposeQueue = 0;     // navi33-native-compute["may_expose_queue"]
};

inline bool isNavi33Gated(const MetalGateInput &in) {
    // Known non-Navi33 PCI IDs (e.g. Navi 32 0x747E, Navi 31 0x744C) are never gated here.
    if (in.pciDeviceId != 0u && in.pciDeviceId != 0x7480u) return false;
    return in.pciDeviceId == 0x7480u || in.p4BootArg;
}

inline MetalGateDecision evaluateNavi33MetalGate(const MetalGateInput &in) {
    if (!isNavi33Gated(in)) return MetalGateDecision::Allow;
    if (in.allowUnready) return MetalGateDecision::AllowOverride;

    // Legacy rednavi_ladder33 does not run the native Navi 33 P4 compute bring-up.
    // On persistent useMetal=1 desktops this caused CoreDisplay crash loops (2026-12-24 22:58).
    if (in.ladder33BootArg && !in.p4BootArg) return MetalGateDecision::BlockLegacyLadder33;

    if (!in.probePresent) {
        return in.inProbe ? MetalGateDecision::WaitForProbe : MetalGateDecision::BlockProbeMissing;
    }
    if (!in.computeDictPresent) return MetalGateDecision::BlockComputeMissing;
    if (in.verified != 1u) return MetalGateDecision::BlockComputeUnverified;
    if (in.mayExposeQueue != 1u) return MetalGateDecision::BlockQueueNotExposed;
    return MetalGateDecision::Allow;
}

inline bool isMetalGateAllowed(MetalGateDecision d) {
    return d == MetalGateDecision::Allow || d == MetalGateDecision::AllowOverride;
}

inline bool isMetalGateBlocked(MetalGateDecision d) {
    return !isMetalGateAllowed(d) && d != MetalGateDecision::WaitForProbe;
}

inline const char *metalGateReason(MetalGateDecision d) {
    switch (d) {
    case MetalGateDecision::Allow:
        return "ready";
    case MetalGateDecision::AllowOverride:
        return "override:rednavi_accel2_allow_unready=1";
    case MetalGateDecision::WaitForProbe:
        return "waiting-for-rednavi-probe";
    case MetalGateDecision::BlockProbeMissing:
        return "blocked:rednavi-probe-missing";
    case MetalGateDecision::BlockComputeMissing:
        return "blocked:navi33-native-compute-missing";
    case MetalGateDecision::BlockComputeUnverified:
        return "blocked:navi33-native-compute-unverified";
    case MetalGateDecision::BlockQueueNotExposed:
        return "blocked:navi33-may-expose-queue-0";
    case MetalGateDecision::BlockLegacyLadder33:
        return "blocked:legacy-rednavi_ladder33-without-p4";
    }
    return "blocked:unknown";
}

} // namespace rn_accel2

#endif
