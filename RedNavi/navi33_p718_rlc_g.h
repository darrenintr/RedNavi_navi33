#ifndef REDNAVI_NAVI33_P718_RLC_G_H
#define REDNAVI_NAVI33_P718_RLC_G_H
// SPDX-License-Identifier: BSD-3-Clause
// P7.18: Navi33 GC11.0.2 RLC-G ucode transfer through the PSP ring.
// Source must be an independently pinned gc_11_0_2_rlc.bin RLC-G
// ucode payload (common header ucode_size/ucode_array_offset), NOT
// the complete firmware container. Firmware Type 8 (GFX_FW_TYPE_RLC_G).
// Admission requires all prior P7.17 records at fence 16, healthy PSP
// transport, retained GART staging and a fresh explicit boot opt-in.
// PSP acceptance alone does NOT start the RLC, IMU, GC or MES.
// Pure host-testable admission policy (no hardware I/O).
#include "navi33_p7_firmware.h"

namespace rn_navi33::p718_rlc_g {

using p7_fw::kCommandId;
using p7_fw::kArgumentCount;
using p7_fw::kPage;
using p7_fw::kStageMaxBytes;
constexpr uint32_t kFirmwareType = 8u; // GFX_FW_TYPE_RLC_G
constexpr uint32_t kPriorFence = 16u;
constexpr uint32_t kExpectedFence = kPriorFence + 1;

enum class Error : uint8_t {
    Ok = 0, Disabled, NoExplicitOptIn, IdentityUnverified, GcIpMismatch, NoPspRing,
    TmrNotAccepted, SdmaNotAccepted, PfpNotAccepted, P0NotAccepted, P1NotAccepted,
    MeNotAccepted, MeP0NotAccepted, MeP1NotAccepted, MecNotAccepted, MecP3NotAccepted,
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
    bool mecAccepted = false, mecP3Accepted = false;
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

} // namespace rn_navi33::p718_rlc_g
#endif
