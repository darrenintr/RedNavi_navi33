// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Host tests for RedNaviAccel2 Navi 33 fail-closed Metal readiness gate.

#include "rn_accel2_metal_gate.h"

#include <cstdio>

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        failures++;
    }
}

int main() {
    using rn_accel2::MetalGateDecision;
    using rn_accel2::MetalGateInput;
    using rn_accel2::evaluateNavi33MetalGate;
    using rn_accel2::isMetalGateAllowed;
    using rn_accel2::isMetalGateBlocked;
    using rn_accel2::metalGateReason;

    // 1. Healthy RX 7600 (Navi 33) P4 boot passes.
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x7480u;
        in.p4BootArg = true;
        in.probePresent = true;
        in.computeDictPresent = true;
        in.verified = 1u;
        in.mayExposeQueue = 1u;
        const auto d = evaluateNavi33MetalGate(in);
        check(d == MetalGateDecision::Allow, "healthy Navi 33 P4 must allow");
        check(isMetalGateAllowed(d) && !isMetalGateBlocked(d), "Allow helper flags");
    }

    // 2. Non-Navi33 cards (Navi 32 0x747E, Navi 31 0x744C) are never gated here.
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x747Eu;
        in.p4BootArg = true; // even if stray arg exists, do not gate known Navi 32
        in.probePresent = false;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::Allow, "Navi 32 must not be gated");
        in.pciDeviceId = 0x744Cu;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::Allow, "Navi 31 must not be gated");
    }

    // 3. P4 built without RLC autoload (2026-12-25 11:20): probe present, compute dict absent.
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x7480u;
        in.p4BootArg = true;
        in.probePresent = true;
        in.computeDictPresent = false;
        const auto d = evaluateNavi33MetalGate(in);
        check(d == MetalGateDecision::BlockComputeMissing, "missing compute dict must block");
        check(isMetalGateBlocked(d) && !isMetalGateAllowed(d), "blocked helper flags");
        check(metalGateReason(d)[0] == 'b', "reason string prefixed with blocked");
    }

    // 4. Compute dict present but unverified or queue not exposed (failed RLC/SMU/MES).
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x7480u;
        in.p4BootArg = true;
        in.probePresent = true;
        in.computeDictPresent = true;
        in.verified = 0u;
        in.mayExposeQueue = 1u;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::BlockComputeUnverified,
              "verified=0 must block");
        in.verified = 1u;
        in.mayExposeQueue = 0u;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::BlockQueueNotExposed,
              "may_expose_queue=0 must block");
    }

    // 5. Legacy rednavi_ladder33 without P4 (2026-12-24 22:58-23:00 crash loop) blocks.
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x7480u;
        in.p4BootArg = false;
        in.ladder33BootArg = true;
        in.probePresent = true;
        in.computeDictPresent = false;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::BlockLegacyLadder33,
              "legacy ladder33 without P4 must block");
    }

    // 6. Probe not yet registered: wait in probe(), block in start()/rnBringUp().
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x7480u;
        in.p4BootArg = true;
        in.probePresent = false;
        in.inProbe = true;
        const auto dp = evaluateNavi33MetalGate(in);
        check(dp == MetalGateDecision::WaitForProbe, "missing probe in probe() waits");
        check(!isMetalGateAllowed(dp) && !isMetalGateBlocked(dp), "wait is neither allow nor block");
        in.inProbe = false;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::BlockProbeMissing,
              "missing probe outside probe() fails closed");
    }

    // 7. Unknown PCI ID with p4BootArg=1 still fails closed.
    {
        MetalGateInput in {};
        in.pciDeviceId = 0u;
        in.p4BootArg = true;
        in.probePresent = true;
        in.computeDictPresent = false;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::BlockComputeMissing,
              "unknown PCI ID with p4 boot-arg must fail closed");
    }

    // 8. Explicit lab override allows unready Navi 33 attach.
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x7480u;
        in.p4BootArg = true;
        in.allowUnready = true;
        in.probePresent = true;
        in.computeDictPresent = false;
        const auto d = evaluateNavi33MetalGate(in);
        check(d == MetalGateDecision::AllowOverride, "allow_unready override");
        check(isMetalGateAllowed(d) && !isMetalGateBlocked(d), "override helper flags");
    }

    // 9. Navi 33 without p4 or ladder33 boot-arg still fails closed if unverified.
    {
        MetalGateInput in {};
        in.pciDeviceId = 0x7480u;
        in.probePresent = true;
        in.computeDictPresent = false;
        check(evaluateNavi33MetalGate(in) == MetalGateDecision::BlockComputeMissing,
              "Navi 33 missing P4 arg and unverified compute must block");
    }

    if (failures) {
        std::printf("rn_accel2_metal_gate_test: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("rn_accel2_metal_gate_test: ok\n");
    return 0;
}
