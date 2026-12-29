#ifndef REDNAVI_NAVI33_P722_MES_SCHED_DATA_H
#define REDNAVI_NAVI33_P722_MES_SCHED_DATA_H
// SPDX-License-Identifier: BSD-3-Clause
// P7.22: pinned Linux-selected Navi33 mes_sched_data PSP load
// Type 34, prior completed PSP fence 20. This does not
// start a MES scheduler, GC engine, RLC or hardware queues.
// Strong GART/DMA/PSP/source guards and independent boot-time opt-in.
#include "navi33_p7_firmware.h"

namespace rn_navi33::p722_mes_sched_data {

using p7_fw::kCommandId;
using p7_fw::kArgumentCount;
using p7_fw::kPage;
using p7_fw::kStageMaxBytes;
constexpr uint32_t kFirmwareType = 34u; // Linux CP MES mes_sched_data
constexpr uint32_t kPriorFence = 20u;
constexpr uint32_t kExpectedFence = kPriorFence + 1;

enum class Error : uint8_t {
    Ok = 0, Disabled, NoExplicitOptIn, IdentityUnverified, GcIpMismatch, NoPspRing,
    TmrNotAccepted, SdmaNotAccepted, PfpNotAccepted, P0NotAccepted, P1NotAccepted,
    MeNotAccepted, MeP0NotAccepted, MeP1NotAccepted, MecNotAccepted,
    PriorStageNotAccepted, NoStageExpansion, PreviousFenceMismatch, TransportUnhealthy,
    NoStagingOwner, NoStageMapping, StagePteUnverified, FirmwareMissing,
    FirmwareMetadataUnverified, FirmwareSourceUnverified, FirmwareTargetMismatch,
    EmptyFirmware, StageTooSmall, StageTooLarge, InvalidStageAddress,
};

struct Input {
    static constexpr unsigned step = kPriorFence + 2;
    static constexpr uint32_t type = kFirmwareType;

    bool requested = false, explicitOptIn = false, identityVerified = false;
    uint8_t observedGcMajor = 0, observedGcMinor = 0, observedGcRevision = 0;
    bool pspRingReady = false, tmrAccepted = false;
    bool sdmaBothAccepted = false, pfpAccepted = false, p0Accepted = false;
    bool p1Accepted = false;
    bool meAccepted = false, meP0Accepted = false, meP1Accepted = false;
    bool mecAccepted = false, priorStageAccepted = false;
    bool stageExpansionVerified = false;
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

} // namespace rn_navi33::p722_mes_sched_data
#endif
