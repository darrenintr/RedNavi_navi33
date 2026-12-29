// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_P7_LOAD_H
#define REDNAVI_NAVI33_P7_LOAD_H

#include <stddef.h>
#include "navi33_p7_firmware.h"

namespace rn_navi33::p7_fw {

// P7.5 captures the retained mapping once. A later step may recheck ownership,
// but cannot substitute another allocation for this chain's admission evidence.
struct Staging {
    bool identityVerified = false, pspRingReady = false;
    uint8_t observedGcMajor = 0, observedGcMinor = 0, observedGcRevision = 0;
    uint8_t observedSdmaMajor = 0, observedSdmaMinor = 0, observedSdmaRevision = 0;
    bool stageOwnerRetained = false, stageMapped = false, stagePteVerified = false;
    uint64_t stageBytes = 0, stageGpuVa = 0;
    uint64_t gartStart = 0, gartEnd = 0; // inclusive
};

// A source can supply more than one image (e.g. ME code and two data stacks).
// Keep the declared extent independent of the compiled array length.
struct Source {
    bool present = false, metadataVerified = false, sourceVerified = false;
    uint32_t major = 0, minor = 0, revision = 0, version = 0;
};

struct Image {
    Source source{};
    const uint8_t *data = nullptr;
    uint64_t size = 0;
    uint64_t bytes = 0;
};

template<size_t N>
constexpr Image image(const Source &source, const uint8_t (&data)[N], uint64_t bytes) {
    return {source, data, N, bytes};
}

// RLC, IMU and MES declare presence per payload, even when two images
// share the same verified source container.
template<size_t N>
constexpr Image payload(Source source, const uint8_t (&data)[N], uint64_t bytes) {
    source.present = bytes != 0;
    return image(source, data, bytes);
}

struct Load {
    unsigned step;
    uint32_t firmwareType;
    const char *property;
    const char *loaded;
    const Image &image;
    bool requested, optIn, expanded;
    uint32_t error;
    bool mayLoad;
};

struct StepStatus {
    bool fenceOk = false, responseValid = false, accepted = false;
    uint32_t transportError = 0;
    bool quarantined = false;
    uint32_t wptrAfter = 0, rptrFinal = 0;
    uint32_t fenceExpected = 0, fenceObserved = 0;
};

struct Submission : StepStatus {
    bool submitted = false;
    uint32_t status = UINT32_MAX;
    uint32_t fwAddrLo = 0, fwAddrHi = 0;
    uint32_t wptrBefore = 0, rptrBefore = 0, rptrAfterKick = 0;
    uint32_t fenceBefore = 0, polls = 0;

    void finish(const uint32_t (&response)[4], uint32_t expected) {
        status = responseValid ? response[0] : UINT32_MAX;
        fwAddrLo = responseValid ? response[2] : 0;
        fwAddrHi = responseValid ? response[3] : 0;
        accepted = responseValid && fenceOk && status == 0 &&
                   fenceExpected == expected && fenceObserved == expected;
    }
};

// The per-stage headers expose only the prerequisites for that command.
// The BO owner, source, previous response and live quarantine are independent.
template<class Input>
inline Input prepare(const Staging &stage, const StepStatus (&step)[25],
                     const Image &fw, uint32_t requestedStep, bool optIn,
                     bool mayLoadIp, bool expanded, bool quarantined) {
    constexpr unsigned n = Input::step;
    const auto &prev = step[n - 1];
    Input in{};
    in.requested = requestedStep >= n + 2;
    in.explicitOptIn = optIn;
    in.identityVerified = stage.identityVerified;
    if constexpr (n <= 6) {
        in.observedSdmaMajor = stage.observedSdmaMajor;
        in.observedSdmaMinor = stage.observedSdmaMinor;
        in.observedSdmaRevision = stage.observedSdmaRevision;
    } else {
        in.observedGcMajor = stage.observedGcMajor;
        in.observedGcMinor = stage.observedGcMinor;
        in.observedGcRevision = stage.observedGcRevision;
    }
    in.pspRingReady = stage.pspRingReady;
    in.tmrAccepted = step[4].accepted && (n != 5 || mayLoadIp);
    if constexpr (n == 6) in.th0Accepted = step[5].accepted;
    if constexpr (n >= 7) in.sdmaBothAccepted = step[5].accepted && step[6].accepted;
    if constexpr (n >= 8) in.pfpAccepted = step[7].accepted;
    if constexpr (n >= 9) in.p0Accepted = step[8].accepted;
    if constexpr (n >= 10) in.p1Accepted = step[9].accepted;
    if constexpr (n >= 11) in.meAccepted = step[10].accepted;
    if constexpr (n >= 12) in.meP0Accepted = step[11].accepted;
    if constexpr (n >= 13) in.meP1Accepted = step[12].accepted;
    if constexpr (n >= 14) in.mecAccepted = step[13].accepted;
    if constexpr (n == 15) in.mecP0Accepted = prev.accepted;
    if constexpr (n == 16) in.mecP1Accepted = prev.accepted;
    if constexpr (n == 17) in.mecP2Accepted = prev.accepted;
    if constexpr (n == 18) in.mecP3Accepted = prev.accepted;
    if constexpr (n == 19) in.rlcGAccepted = prev.accepted;
    if constexpr (n == 20) in.imuIAccepted = prev.accepted;
    if constexpr (n >= 21) in.priorStageAccepted = prev.accepted;
    if constexpr (n >= 13) in.stageExpansionVerified = expanded;

    in.previousFenceExpected = prev.fenceExpected;
    in.previousFenceObserved = prev.fenceObserved;
    in.transportHealthy = prev.fenceOk && prev.responseValid &&
        !prev.transportError && !prev.quarantined && !quarantined;
    in.stageOwnerRetained = stage.stageOwnerRetained;
    in.stageMapped = stage.stageMapped;
    in.stagePteVerified = stage.stagePteVerified;
    in.stageBytes = stage.stageBytes;
    in.stageGpuVa = stage.stageGpuVa;
    in.gartStart = stage.gartStart;
    in.gartEnd = stage.gartEnd;

    in.firmwarePresent = fw.source.present;
    in.firmwareMetadataVerified = fw.source.metadataVerified;
    in.firmwareSourceVerified = fw.source.sourceVerified;
    in.firmwareIpMajor = fw.source.major;
    in.firmwareIpMinor = fw.source.minor;
    in.firmwareIpRevision = fw.source.revision;
    in.firmwareBytes = fw.bytes;
    return in;
}

} // namespace rn_navi33::p7_fw
#endif
