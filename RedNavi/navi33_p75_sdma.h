#ifndef REDNAVI_NAVI33_P75_SDMA_H
#define REDNAVI_NAVI33_P75_SDMA_H
// SPDX-License-Identifier: BSD-3-Clause
// P7.5: admit exactly one Navi33 SDMA 6.0.2 Context Thread LOAD_IP_FW.
// No hardware I/O in this header. PSP submits only after a separate opt-in.
#include "navi33_p7_firmware.h"

namespace rn_navi33::p75_sdma {

using p7_fw::kCommandId;
using p7_fw::kArgumentCount;
using p7_fw::kPage;
using p7_fw::kMaxStageBytes;
constexpr uint32_t kFirmwareType = 71u; // GFX_FW_TYPE_SDMA_UCODE_TH0
constexpr uint32_t kPriorFence = 3u;
constexpr uint32_t kExpectedFence = kPriorFence + 1;

enum class Error : uint8_t {
    Ok = 0, Disabled, NoExplicitOptIn, IdentityUnverified, SdmaIpMismatch, NoPspRing,
    TmrNotAccepted, PreviousFenceMismatch, TransportUnhealthy, NoStagingOwner,
    NoStageMapping, StagePteUnverified, FirmwareMissing, FirmwareMetadataUnverified,
    FirmwareSourceUnverified, FirmwareTargetMismatch, EmptyFirmware, StageTooSmall,
    StageTooLarge, InvalidStageAddress,
};

struct Input {
    static constexpr unsigned step = kPriorFence + 2;
    static constexpr uint32_t type = kFirmwareType;

    bool requested = false, explicitOptIn = false, identityVerified = false;
    uint8_t observedSdmaMajor = 0, observedSdmaMinor = 0, observedSdmaRevision = 0;
    bool pspRingReady = false, tmrAccepted = false;
    uint32_t previousFenceExpected = 0, previousFenceObserved = 0;
    bool transportHealthy = false;
    bool stageOwnerRetained = false, stageMapped = false, stagePteVerified = false;
    bool firmwarePresent = false, firmwareMetadataVerified = false;
    bool firmwareSourceVerified = false;
    uint32_t firmwareIpMajor = 0, firmwareIpMinor = 0, firmwareIpRevision = 0;
    uint64_t firmwareBytes = 0, stageBytes = 0, stageGpuVa = 0;
    uint64_t gartStart = 0, gartEnd = 0;
};

using Report = p7_fw::Report<Error>;
inline Report inspect(const Input &in) {
    return p7_fw::inspect<Error>(in);
}

} // namespace rn_navi33::p75_sdma
#endif
