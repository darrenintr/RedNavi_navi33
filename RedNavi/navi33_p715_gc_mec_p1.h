#ifndef REDNAVI_NAVI33_P715_GC_MEC_P1_H
#define REDNAVI_NAVI33_P715_GC_MEC_P1_H
// SPDX-License-Identifier: BSD-3-Clause
// P7.15: Navi33 GC11.0.2 RS64 MEC P1_STACK data microcode.
// Linux uses the identical pinned GFX v2.0 MEC data region for
// each MEC P0..P7 stack with a distinct PSP firmware type.
// This stage permits only LOAD_IP_FW(type 95) after MEC P0_STACK
// type 94 was accepted at prior fence 13 and the retained
// explicitly expanded DMA stage remains mapped and verified.
// No MEC P2..P7, RLC, MES or graphics queues start.
// Pure host-testable admission policy (no hardware I/O).
#include "navi33_p7_firmware.h"

namespace rn_navi33::p715_gc_mec_p1 {

using p7_fw::kCommandId;
using p7_fw::kArgumentCount;
using p7_fw::kPage;
using p7_fw::kStageMaxBytes;
constexpr uint32_t kFirmwareType = 95u; // GFX_FW_TYPE_RS64_MEC_P1_STACK
constexpr uint32_t kPriorFence = 13u;
constexpr uint32_t kExpectedFence = kPriorFence + 1;

enum class Error : uint8_t {
    Ok = 0, Disabled, NoExplicitOptIn, IdentityUnverified, GcIpMismatch, NoPspRing,
    TmrNotAccepted, SdmaNotAccepted, PfpNotAccepted, P0NotAccepted, P1NotAccepted,
    MeNotAccepted, MeP0NotAccepted, MeP1NotAccepted, MecNotAccepted, MecP0NotAccepted,
    NoStageExpansion, PreviousFenceMismatch, TransportUnhealthy, NoStagingOwner,
    NoStageMapping, StagePteUnverified, FirmwareMissing, FirmwareMetadataUnverified,
    FirmwareSourceUnverified, FirmwareTargetMismatch, EmptyFirmware, StageTooSmall,
    StageTooLarge, InvalidStageAddress,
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
    bool mecAccepted = false, mecP0Accepted = false;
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

} // namespace rn_navi33::p715_gc_mec_p1
#endif
