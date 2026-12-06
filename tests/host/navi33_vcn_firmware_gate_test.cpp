// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#include "navi33_vcn.h"
#include <cassert>

using namespace rn_navi33::vcn;

static Input ready() {
    Input in{};
    in.requested = true;
    in.identityVerified = true;
    in.vcnMajor = kExpectedMajor;
    in.vcnMinor = kExpectedMinor;
    in.vcnRevision = kExpectedRevision;
    in.vcnSeg0Dword = 0x7800u;
    in.vcnSeg1Dword = 0x7e00u;
    in.mmhubReady = true;
    in.pspRingReady = true;
    in.tmrAccepted = true;
    in.firmwarePresent = true;
    in.firmwareSourceVerified = true;
    in.firmwareIpMajor = kExpectedMajor;
    in.firmwareIpMinor = kExpectedMinor;
    in.firmwareBytes = 16u;
    in.ringGpuVa = 0x101000ull;
    in.ringBytes = kUnifiedRingBytes;
    in.sharedGpuVa = 0x102000ull;
    in.sharedBytes = kSharedBufBytes;
    in.gartStart = 0x100000ull;
    in.gartEnd = 0x1fffffull;
    return in;
}

int main() {
    const uint64_t firmwareStage = 0x103000ull;
    {
        const Report report = inspect(ready(), firmwareStage);
        assert(report.error == Error::Ok);
        assert(report.mayStart);
        assert(report.pspLoadWords[2] == 16u);
        assert(report.pspLoadWords[3] == kPspFwTypeVcn);
    }
    {
        Input in = ready();
        in.firmwareSourceVerified = false;
        const Report report = inspect(in, firmwareStage);
        assert(report.error == Error::FirmwareSourceUnverified);
        assert(!report.mayStart);
    }
    return 0;
}
