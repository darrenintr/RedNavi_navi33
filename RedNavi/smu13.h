// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// SMU 13.0.x message interface (MP1 mailbox), written against the compat layer so it can move into a ported
// amdgpu smu_v13_0 later. Protocol and message numbers: Linux drivers/gpu/drm/amd/pm/swsmu (smu_cmn.c,
// pmfw_if/smu_v13_0_0_ppsmc.h; SMU 13.0.10 uses the smu_v13_0_0 tables).
#ifndef REDNAVI_SMU13_H
#define REDNAVI_SMU13_H

#include <amd/rn_device.h>

#define PPSMC_MSG_TestMessage 0x1
#define PPSMC_MSG_GetSmuVersion 0x2
#define PPSMC_MSG_GetDriverIfVersion 0x3
#define PPSMC_MSG_SetAllowedFeaturesMaskLow 0x4
#define PPSMC_MSG_SetAllowedFeaturesMaskHigh 0x5
#define PPSMC_MSG_EnableAllSmuFeatures 0x6
#define PPSMC_MSG_DisableSmuFeaturesLow 0xA
#define PPSMC_MSG_DisableSmuFeaturesHigh 0xB
#define PPSMC_MSG_SetDriverDramAddrHigh 0xE
#define PPSMC_MSG_SetDriverDramAddrLow 0xF
#define PPSMC_MSG_SetToolsDramAddrHigh 0x10
#define PPSMC_MSG_SetToolsDramAddrLow 0x11
#define PPSMC_MSG_RunDcBtc 0x36
#define PPSMC_MSG_TransferTableSmu2Dram 0x12
#define PPSMC_MSG_TransferTableDram2Smu 0x13
#define PPSMC_MSG_GetMinDpmFreq 0x1D
#define PPSMC_MSG_GetMaxDpmFreq 0x1E
#define PPSMC_MSG_GetDpmFreqByIndex 0x1F
#define PPSMC_MSG_NotifyPowerSource 0x35
#define PPSMC_MSG_SetSoftMinByFreq 0x19      // smu_v13_0_0_ppsmc.h / smu_v13_0_7_ppsmc.h; argument (PPCLK_e << 16) | MHz
#define PPSMC_MSG_SetSoftMaxByFreq 0x1A
#define PPSMC_MSG_SetHardMinByFreq 0x1B
#define PPSMC_MSG_SetHardMaxByFreq 0x1C
#define PPSMC_MSG_AllowGfxOff 0x28
#define PPSMC_MSG_DisallowGfxOff 0x29
#define PPSMC_MSG_PowerUpVcn 0x2A          // the same number in smu_v13_0_0_ppsmc.h and smu_v13_0_7_ppsmc.h; argument instance << 16
#define PPSMC_MSG_PowerDownVcn 0x2B
#define PPSMC_MSG_PrepareMp1ForUnload 0x2E
#define PPSMC_MSG_Mode1Reset 0x2F
#define PPSMC_MSG_SetPptLimit 0x32
#define PPSMC_MSG_GetPptLimit 0x33
#define PPSMC_MSG_GetRunningSmuFeaturesLow 0xC
#define PPSMC_MSG_GetRunningSmuFeaturesHigh 0xD

#define PPSMC_Result_OK 0x1
#define PPSMC_Result_Failed 0xFF
#define PPSMC_Result_UnknownCmd 0xFE
#define PPSMC_Result_CmdRejectedPrereq 0xFD
#define PPSMC_Result_CmdRejectedBusy 0xFC

// Register offsets from the Linux headers (dwords, MP1 base index 0).
#define mmMP1_SMN_C2PMSG_66 0x0282
#define mmMP1_SMN_C2PMSG_66_BASE_IDX 0
#define mmMP1_SMN_C2PMSG_82 0x0292
#define mmMP1_SMN_C2PMSG_82_BASE_IDX 0
#define mmMP1_SMN_C2PMSG_90 0x029a
#define mmMP1_SMN_C2PMSG_90_BASE_IDX 0

#ifdef __cplusplus
extern "C" {
#endif

// One lock per loaded RedNavi Kext image, shared across cooperating SMU
// callers and service instances. Not a hardware mailbox lease.
struct mutex *rn_smu_host_coordinator(void);

// Native first-message transport after a same-boot, acknowledged PMFW load.
// The caller must exclude other host drivers for the complete initialization
// window. This state and the image-wide caller claim must never be reset to
// retry a timed-out request. No mailbox ownership is inferred here.
struct rn_smu13_version_state { bool consumed; };
struct rn_smu13_version_result {
    u32 response_before, response_after_clear, response, version, polls;
    bool response_clear_written, parameter_clear_written, command_sent;
    bool timed_out, verified;
    u64 elapsed_ns;
};
int rn_smu13_get_version_once(struct rn_device *adev,
                            struct rn_smu13_version_state *state,
                            struct rn_smu13_version_result *result);

// Sends one message and waits for the answer. Returns 0 and the answer argument in *out, or a negative errno:
// -ETIMEDOUT (no answer, or the previous message never completed, nothing was sent in that case),
// -EREMOTEIO (SMU failed the message), -EOPNOTSUPP (unknown command), -EBUSY / -EAGAIN (rejected).
// *resp gets the raw response register value when it is not NULL.
int rn_smu13_send(struct rn_device *adev, u32 msg, u32 arg, u32 *out, u32 *resp, unsigned long timeout_us);

#ifdef __cplusplus
}
#endif

#endif
