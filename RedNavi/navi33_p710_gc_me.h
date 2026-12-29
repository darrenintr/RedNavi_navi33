#ifndef REDNAVI_NAVI33_P710_GC_ME_H
#define REDNAVI_NAVI33_P710_GC_ME_H
// SPDX-License-Identifier: BSD-3-Clause
// P7.10: Navi33 GC11.0.2 RS64 ME *instruction* microcode.
// PSP LOAD_IP_FW(type 88) is only allowed after verified PFP
// instruction, P0 Stack and P1 Stack acceptance at prior fence 8.
// No ME data stack, MEC/RLC/MES, or GPU engine/queue is started.
// Pure host-testable admission policy (no hardware I/O).
#include "navi33_p7_firmware.h"

namespace rn_navi33::p710_gc_me {

using p7_fw::kCommandId;
using p7_fw::kArgumentCount;
using p7_fw::kPage;
using p7_fw::kStageMaxBytes;
constexpr uint32_t kFirmwareType = 88u; // GFX_FW_TYPE_RS64_ME
constexpr uint32_t kPriorFence = 8u;
constexpr uint32_t kExpectedFence = kPriorFence + 1;

enum class Error : uint8_t {
    Ok = 0, Disabled, NoExplicitOptIn, IdentityUnverified, GcIpMismatch, NoPspRing,
    TmrNotAccepted, SdmaNotAccepted, PfpNotAccepted, P0NotAccepted, P1NotAccepted,
    PreviousFenceMismatch, TransportUnhealthy, NoStagingOwner, NoStageMapping,
    StagePteUnverified, FirmwareMissing, FirmwareMetadataUnverified,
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

} // namespace rn_navi33::p710_gc_me
#endif
