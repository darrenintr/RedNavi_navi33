#ifndef REDNAVI_NAVI33_P711_GC_ME_P0_H
#define REDNAVI_NAVI33_P711_GC_ME_P0_H
// SPDX-License-Identifier: BSD-3-Clause
// P7.11: Navi33 GC11.0.2 RS64 ME P0_STACK data microcode.
// PSP LOAD_IP_FW(type 92) is only allowed after verified PFP
// instruction, PFP P0/P1 stacks AND ME instructions at fence 9.
// No ME P1 stack, MEC/RLC/MES, or GPU engine/queue is started.
// Pure host-testable admission policy (no hardware I/O).
#include "navi33_p7_firmware.h"

namespace rn_navi33::p711_gc_me_p0 {

using p7_fw::kCommandId;
using p7_fw::kArgumentCount;
using p7_fw::kPage;
using p7_fw::kStageMaxBytes;
constexpr uint32_t kFirmwareType = 92u; // GFX_FW_TYPE_RS64_ME_P0_STACK
constexpr uint32_t kPriorFence = 9u;
constexpr uint32_t kExpectedFence = kPriorFence + 1;

enum class Error : uint8_t {
    Ok = 0, Disabled, NoExplicitOptIn, IdentityUnverified, GcIpMismatch, NoPspRing,
    TmrNotAccepted, SdmaNotAccepted, PfpNotAccepted, P0NotAccepted, P1NotAccepted,
    MeNotAccepted, PreviousFenceMismatch, TransportUnhealthy, NoStagingOwner,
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
    bool meAccepted = false;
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

} // namespace rn_navi33::p711_gc_me_p0
#endif
