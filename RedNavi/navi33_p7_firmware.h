// SPDX-License-Identifier: BSD-3-Clause
#ifndef REDNAVI_NAVI33_P7_FIRMWARE_H
#define REDNAVI_NAVI33_P7_FIRMWARE_H

#include <stdint.h>

namespace rn_navi33::p7_fw {

constexpr uint32_t kCommandId = 0x06u; // PSP GFX_CMD_ID_LOAD_IP_FW
constexpr uint32_t kArgumentCount = 4u;
constexpr uint64_t kPage = 4096ull;
constexpr uint64_t kStageMaxBytes = 1ull << 20;
constexpr uint64_t kMaxStageBytes = kStageMaxBytes; // SDMA spelling

template<class Error>
struct Report {
    Error error = Error::Disabled;
    bool mayLoad = false;
    uint32_t words[kArgumentCount]{};
};

// Step is the suffix in P7.5 ... P7.24. Keep each stage's Input and Error
// separate: its prerequisites differ, and gate_error is published numerically.
// The first failed check wins. A rejection always leaves the PSP words zero.
template<class Error, class Input>
inline Report<Error> inspect(const Input &in) {
    constexpr unsigned Step = Input::step;
    static_assert(Step >= 5 && Step <= 24);
    if (!in.requested) return {};
    if (!in.explicitOptIn) return {Error::NoExplicitOptIn};
    if (!in.identityVerified) return {Error::IdentityUnverified};

    constexpr uint32_t major = Step <= 6 ? 6u : 11u;
    if constexpr (Step <= 6) {
        if (in.observedSdmaMajor != major || in.observedSdmaMinor != 0 ||
            in.observedSdmaRevision != 2) return {Error::SdmaIpMismatch};
    } else {
        if (in.observedGcMajor != major || in.observedGcMinor != 0 ||
            in.observedGcRevision != 2) return {Error::GcIpMismatch};
    }
    if (!in.pspRingReady) return {Error::NoPspRing};
    if (!in.tmrAccepted) return {Error::TmrNotAccepted};
    if constexpr (Step == 6)
        if (!in.th0Accepted) return {Error::Th0NotAccepted};
    if constexpr (Step >= 7)
        if (!in.sdmaBothAccepted) return {Error::SdmaNotAccepted};
    if constexpr (Step >= 8)
        if (!in.pfpAccepted) return {Error::PfpNotAccepted};
    if constexpr (Step >= 9)
        if (!in.p0Accepted) return {Error::P0NotAccepted};
    if constexpr (Step >= 10)
        if (!in.p1Accepted) return {Error::P1NotAccepted};
    if constexpr (Step >= 11)
        if (!in.meAccepted) return {Error::MeNotAccepted};
    if constexpr (Step >= 12)
        if (!in.meP0Accepted) return {Error::MeP0NotAccepted};
    if constexpr (Step >= 13)
        if (!in.meP1Accepted) return {Error::MeP1NotAccepted};
    if constexpr (Step >= 14)
        if (!in.mecAccepted) return {Error::MecNotAccepted};

    // From MEC P1 onward the immediately preceding stage is also mandatory.
    if constexpr (Step == 15)
        if (!in.mecP0Accepted) return {Error::MecP0NotAccepted};
    if constexpr (Step == 16)
        if (!in.mecP1Accepted) return {Error::MecP1NotAccepted};
    if constexpr (Step == 17)
        if (!in.mecP2Accepted) return {Error::MecP2NotAccepted};
    if constexpr (Step == 18)
        if (!in.mecP3Accepted) return {Error::MecP3NotAccepted};
    if constexpr (Step == 19)
        if (!in.rlcGAccepted) return {Error::RlcGNotAccepted};
    if constexpr (Step == 20)
        if (!in.imuIAccepted) return {Error::ImuINotAccepted};
    if constexpr (Step >= 21)
        if (!in.priorStageAccepted) return {Error::PriorStageNotAccepted};
    if constexpr (Step >= 13)
        if (!in.stageExpansionVerified) return {Error::NoStageExpansion};

    constexpr uint32_t prior = Step - 2;
    if (in.previousFenceExpected != prior || in.previousFenceObserved != prior)
        return {Error::PreviousFenceMismatch};
    if (!in.transportHealthy) return {Error::TransportUnhealthy};
    if (!in.stageOwnerRetained) return {Error::NoStagingOwner};
    if (!in.stageMapped) return {Error::NoStageMapping};
    if (!in.stagePteVerified) return {Error::StagePteUnverified};
    if (!in.firmwarePresent) return {Error::FirmwareMissing};
    if (!in.firmwareMetadataVerified) return {Error::FirmwareMetadataUnverified};
    if (!in.firmwareSourceVerified) return {Error::FirmwareSourceUnverified};

    // The observed IP was pinned above, including the revision.
    if (in.firmwareIpMajor != major ||
        in.firmwareIpMinor != 0 || in.firmwareIpRevision != 2)
        return {Error::FirmwareTargetMismatch};
    if (!in.firmwareBytes || in.firmwareBytes > UINT32_MAX || (in.firmwareBytes & 3u))
        return {Error::EmptyFirmware};
    if (in.firmwareBytes > in.stageBytes) return {Error::StageTooSmall};
    if (in.stageBytes > kStageMaxBytes) return {Error::StageTooLarge};
    // stageBytes is nonzero. gartEnd is inclusive. Subtract only after ordering.
    if (!in.stageGpuVa || (in.stageGpuVa & (kPage - 1)) ||
        in.stageGpuVa < in.gartStart || in.stageGpuVa > in.gartEnd ||
        in.stageBytes - 1 > in.gartEnd - in.stageGpuVa)
        return {Error::InvalidStageAddress};

    return {Error::Ok, true, {static_cast<uint32_t>(in.stageGpuVa),
                             static_cast<uint32_t>(in.stageGpuVa >> 32),
                             static_cast<uint32_t>(in.firmwareBytes), Input::type}};
}

} // namespace rn_navi33::p7_fw
#endif
