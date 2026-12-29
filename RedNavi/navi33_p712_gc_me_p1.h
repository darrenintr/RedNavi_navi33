#ifndef REDNAVI_NAVI33_P712_GC_ME_P1_H
#define REDNAVI_NAVI33_P712_GC_ME_P1_H
// SPDX-License-Identifier: BSD-3-Clause
// P7.12: Navi33 GC11.0.2 RS64 ME P1_STACK data microcode.
// Linux stages the same pinned GFX v2.0 ME data segment for both
// ME P0 and P1 stacks; PSP firmware types are distinct (92 vs 93).
// LOAD_IP_FW(type 93) requires prior P0 success at fence 10.
// ME/MEC/RLC/MES and GPU engine/queue startup stay disabled.
// Pure host-testable admission policy (no hardware I/O).
#include "navi33_p7_firmware.h"

namespace rn_navi33::p712_gc_me_p1 {

using p7_fw::kCommandId;
using p7_fw::kArgumentCount;
using p7_fw::kPage;
using p7_fw::kStageMaxBytes;
constexpr uint32_t kFirmwareType = 93u; // GFX_FW_TYPE_RS64_ME_P1_STACK
constexpr uint32_t kPriorFence = 10u;
constexpr uint32_t kExpectedFence = kPriorFence + 1;

enum class Error : uint8_t {
    Ok = 0, Disabled, NoExplicitOptIn, IdentityUnverified, GcIpMismatch, NoPspRing,
    TmrNotAccepted, SdmaNotAccepted, PfpNotAccepted, P0NotAccepted, P1NotAccepted,
    MeNotAccepted, MeP0NotAccepted, PreviousFenceMismatch, TransportUnhealthy,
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
    bool meAccepted = false, meP0Accepted = false;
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

} // namespace rn_navi33::p712_gc_me_p1
#endif
