// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#ifndef REDNAVI_NAVI33_SMU_TELEMETRY_H
#define REDNAVI_NAVI33_SMU_TELEMETRY_H

// Host-portable, strictly read-only SMU 13.0.7 telemetry query & decode helper
// for Navi 33 (RX 7600).
//
// Message IDs, table IDs, and struct layouts are derived from upstream Linux
// drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu_v13_0_7_ppsmc.h,
// drivers/gpu/drm/amd/pm/swsmu/inc/pmfw_if/smu13_driver_if_v13_0_7.h,
// drivers/gpu/drm/amd/pm/swsmu/inc/smu_v13_0_7_pptable.h, and
// drivers/gpu/drm/amd/pm/swsmu/smu13/smu_v13_0_7_ppt.c.
// Live RX 7600 SMU table transfers remain unverified on hardware until booted
// with this code.

#include <stddef.h>
#include <stdint.h>

namespace rn_navi33 {
namespace smu_telemetry {

// SMU 13.0.7 MP1 mailbox messages used by read-only telemetry.
constexpr uint32_t kMsgGetSmuVersion = 0x02u;
constexpr uint32_t kMsgGetDriverIfVersion = 0x03u;
constexpr uint32_t kMsgGetRunningSmuFeaturesLow = 0x0Cu;
constexpr uint32_t kMsgGetRunningSmuFeaturesHigh = 0x0Du;
constexpr uint32_t kMsgSetDriverDramAddrHigh = 0x0Eu;
constexpr uint32_t kMsgSetDriverDramAddrLow = 0x0Fu;
constexpr uint32_t kMsgTransferTableSmu2Dram = 0x12u;

// SMU 13.0.7 table IDs (smu13_driver_if_v13_0_7.h).
constexpr uint32_t kTableComboPptable = 1u;
constexpr uint32_t kTableSmuMetrics = 5u;
constexpr uint32_t kTableOverDrive = 8u;

// Expected versions and PPTable header constants.
// Upstream Linux smu13_driver_if_v13_0_7.h defines 0x35 and format 15/0x80;
// physical RX 7600 PMFW 0x00526000 reports driver_if 0x40 and ComboPPTable
// format_revision=22, format_id=0x87, table_size=0x340.
constexpr uint32_t kMinDriverIfVersion = 0x35u;
constexpr uint32_t kMaxDriverIfVersion = 0x40u;
constexpr uint32_t kExpectedDriverIfVersion = 0x35u;
constexpr uint8_t kExpectedPpTableFormatRev = 15u;
constexpr uint16_t kExpectedPpTableFormatId = 0x80u;
constexpr uint32_t kMinPpTableOffset = 0x340u;
constexpr uint32_t kMaxPpTableOffset = 0x1000u;
constexpr uint32_t kMaxPpTableSize = 0x10000u;

// Array dimensions from smu13_driver_if_v13_0_7.h.
constexpr uint32_t kPpClkCount = 13u;
constexpr uint32_t kTempCount = 13u;
constexpr uint32_t kSviPlaneCount = 5u;
constexpr uint32_t kThrottlerCount = 22u;
constexpr uint32_t kD3HotSeqCount = 4u;
constexpr uint32_t kNumOdFanMaxPoints = 6u;

// PPCLK_e indices.
constexpr uint32_t kClkGfx = 0u;
constexpr uint32_t kClkSoc = 1u;
constexpr uint32_t kClkUclk = 2u;
constexpr uint32_t kClkFclk = 3u;
constexpr uint32_t kClkDclk0 = 4u;
constexpr uint32_t kClkVclk0 = 5u;

// TEMP_e indices.
constexpr uint32_t kTempEdge = 0u;
constexpr uint32_t kTempHotspot = 1u;
constexpr uint32_t kTempMem = 4u;
constexpr uint32_t kTempVrGfx = 5u;
constexpr uint32_t kTempVrMem0 = 6u;
constexpr uint32_t kTempVrMem1 = 7u;
constexpr uint32_t kTempVrSoc = 8u;

// SVI_PLANE_e indices.
constexpr uint32_t kSviGfx = 0u;
constexpr uint32_t kSviSoc = 1u;
constexpr uint32_t kSviVmemp = 2u;

// Feature bits in SMU 13.0.7 running-features mask (64-bit).
constexpr uint32_t kFeatDpmGfxclk = 1u;
constexpr uint32_t kFeatDpmUclk = 3u;
constexpr uint32_t kFeatDpmFclk = 4u;
constexpr uint32_t kFeatDpmSocclk = 5u;
constexpr uint32_t kFeatDsGfxclk = 11u;
constexpr uint32_t kFeatDsUclk = 16u;
constexpr uint32_t kFeatGfxoff = 19u;
constexpr uint32_t kFeatFanControl = 30u;
constexpr uint32_t kFeatMemTempRead = 47u;

namespace wire {

// Exact wire layout of SmuMetrics_t (smu13_driver_if_v13_0_7.h).
struct SmuMetrics {
    uint32_t CurrClock[kPpClkCount];
    uint16_t AverageGfxclkFrequencyTarget;
    uint16_t AverageGfxclkFrequencyPreDs;
    uint16_t AverageGfxclkFrequencyPostDs;
    uint16_t AverageFclkFrequencyPreDs;
    uint16_t AverageFclkFrequencyPostDs;
    uint16_t AverageMemclkFrequencyPreDs;
    uint16_t AverageMemclkFrequencyPostDs;
    uint16_t AverageVclk0Frequency;
    uint16_t AverageDclk0Frequency;
    uint16_t AverageVclk1Frequency;
    uint16_t AverageDclk1Frequency;
    uint16_t PCIeBusy;
    uint16_t dGPU_W_MAX;
    uint16_t padding;
    uint32_t MetricsCounter;
    uint16_t AvgVoltage[kSviPlaneCount];
    uint16_t AvgCurrent[kSviPlaneCount];
    uint16_t AverageGfxActivity;
    uint16_t AverageUclkActivity;
    uint16_t Vcn0ActivityPercentage;
    uint16_t Vcn1ActivityPercentage;
    uint32_t EnergyAccumulator;
    uint16_t AverageSocketPower;
    uint16_t AverageTotalBoardPower;
    uint16_t AvgTemperature[kTempCount];
    uint16_t AvgTemperatureFanIntake;
    uint8_t PcieRate;
    uint8_t PcieWidth;
    uint8_t AvgFanPwm;
    uint8_t Padding;
    uint16_t AvgFanRpm;
    uint8_t ThrottlingPercentage[kThrottlerCount];
    uint32_t D3HotEntryCountPerMode[kD3HotSeqCount];
    uint32_t D3HotExitCountPerMode[kD3HotSeqCount];
    uint32_t ArmMsgReceivedCountPerMode[kD3HotSeqCount];
    uint16_t ApuSTAPMSmartShiftLimit;
    uint16_t ApuSTAPMLimit;
    uint16_t AvgApuSocketPower;
    uint16_t AverageUclkActivity_MAX;
    uint32_t PublicSerialNumberLower;
    uint32_t PublicSerialNumberUpper;
};

static_assert(offsetof(SmuMetrics, CurrClock) == 0x000u, "SmuMetrics.CurrClock offset");
static_assert(offsetof(SmuMetrics, AverageGfxclkFrequencyTarget) == 0x034u, "SmuMetrics.AvgGfxTarget offset");
static_assert(offsetof(SmuMetrics, MetricsCounter) == 0x050u, "SmuMetrics.MetricsCounter offset");
static_assert(offsetof(SmuMetrics, AvgVoltage) == 0x054u, "SmuMetrics.AvgVoltage offset");
static_assert(offsetof(SmuMetrics, AverageGfxActivity) == 0x068u, "SmuMetrics.AvgGfxActivity offset");
static_assert(offsetof(SmuMetrics, AverageSocketPower) == 0x074u, "SmuMetrics.AvgSocketPower offset");
static_assert(offsetof(SmuMetrics, AvgTemperature) == 0x078u, "SmuMetrics.AvgTemperature offset");
static_assert(offsetof(SmuMetrics, PcieRate) == 0x094u, "SmuMetrics.PcieRate offset");
static_assert(offsetof(SmuMetrics, AvgFanPwm) == 0x096u, "SmuMetrics.AvgFanPwm offset");
static_assert(offsetof(SmuMetrics, AvgFanRpm) == 0x098u, "SmuMetrics.AvgFanRpm offset");
static_assert(offsetof(SmuMetrics, ThrottlingPercentage) == 0x09Au, "SmuMetrics.ThrottlingPercentage offset");
static_assert(sizeof(SmuMetrics) == 0x0F0u, "SmuMetrics size");

// Exact wire layout of OverDriveTable_t (smu13_driver_if_v13_0_7.h).
struct OverDriveTable {
    uint32_t FeatureCtrlMask;
    int16_t VoltageOffsetPerZoneBoundary[6];
    uint32_t Reserved;
    int16_t GfxclkFmin;
    int16_t GfxclkFmax;
    uint16_t UclkFmin;
    uint16_t UclkFmax;
    int16_t Ppt;
    int16_t Tdc;
    uint8_t FanLinearPwmPoints[kNumOdFanMaxPoints];
    uint8_t FanLinearTempPoints[kNumOdFanMaxPoints];
    uint16_t FanMinimumPwm;
    uint16_t AcousticTargetRpmThreshold;
    uint16_t AcousticLimitRpmThreshold;
    uint16_t FanTargetTemperature;
    uint8_t FanZeroRpmEnable;
    uint8_t FanZeroRpmStopTemp;
    uint8_t FanMode;
    uint8_t MaxOpTemp;
    uint8_t Padding[4];
    uint32_t Spare[12];
    uint32_t MmHubPadding[8];
};

static_assert(offsetof(OverDriveTable, FeatureCtrlMask) == 0x000u, "OverDriveTable.FeatureCtrlMask offset");
static_assert(offsetof(OverDriveTable, GfxclkFmin) == 0x014u, "OverDriveTable.GfxclkFmin offset");
static_assert(offsetof(OverDriveTable, FanLinearPwmPoints) == 0x020u, "OverDriveTable.FanLinearPwmPoints offset");
static_assert(offsetof(OverDriveTable, FanLinearTempPoints) == 0x026u, "OverDriveTable.FanLinearTempPoints offset");
static_assert(offsetof(OverDriveTable, FanMinimumPwm) == 0x02Cu, "OverDriveTable.FanMinimumPwm offset");
static_assert(offsetof(OverDriveTable, FanZeroRpmEnable) == 0x034u, "OverDriveTable.FanZeroRpmEnable offset");
static_assert(offsetof(OverDriveTable, FanMode) == 0x036u, "OverDriveTable.FanMode offset");
static_assert(sizeof(OverDriveTable) == 0x08Cu, "OverDriveTable size");

// Helper sub-structs matching smu13_driver_if_v13_0_7.h SkuTable_t prefix
// from Version through FwCtfLimit[TEMP_COUNT]. Never instantiated on stack.
struct QuadraticInt {
    uint32_t a, b, c;
};
struct LinearInt {
    uint32_t m, b;
};
struct DpmDescriptor {
    uint8_t Padding;
    uint8_t SnapToDiscrete;
    uint8_t NumDiscreteLevels;
    uint8_t CalculateFopt;
    LinearInt ConversionToAvfsClk;
    uint32_t Padding3[3];
    uint16_t Padding4;
    uint16_t FoptimalDc;
    uint16_t FoptimalAc;
    uint16_t Padding2;
};
static_assert(sizeof(DpmDescriptor) == 32u, "DpmDescriptor size");

struct SkuTablePrefix {
    uint32_t Version;
    uint32_t FeaturesToRun[2];
    uint8_t TotalPowerConfig;
    uint8_t CustomerVariant;
    uint8_t MemoryTemperatureTypeMask;
    uint8_t SmartShiftVersion;
    uint16_t SocketPowerLimitAc[4];
    uint16_t SocketPowerLimitDc[4];
    uint16_t SocketPowerLimitSmartShift2;
    uint8_t EnableLegacyPptLimit;
    uint8_t UseInputTelemetry;
    uint8_t SmartShiftMinReportedPptinDcs;
    uint8_t PaddingPpt;
    uint16_t VrTdcLimit[3];
    uint16_t PlatformTdcLimit[3];
    uint16_t TemperatureLimit[kTempCount];
    uint16_t HwCtfTempLimit;
    uint16_t PaddingInfra;
    uint32_t FitControllerFailureRateLimit;
    uint32_t FitControllerGfxDutyCycle;
    uint32_t FitControllerSocDutyCycle;
    uint32_t FitControllerSocOffset;
    uint32_t GfxApccPlusResidencyLimit;
    uint32_t ThrottlerControlMask;
    uint32_t FwDStateMask;
    uint16_t UlvVoltageOffset[2];
    uint16_t UlvVoltageOffsetU;
    uint16_t DeepUlvVoltageOffsetSoc;
    uint16_t DefaultMaxVoltage[2];
    uint16_t BoostMaxVoltage[2];
    int16_t VminTempHystersis[2];
    int16_t VminTempThreshold[2];
    uint16_t Vmin_Hot_T0[2];
    uint16_t Vmin_Cold_T0[2];
    uint16_t Vmin_Hot_Eol[2];
    uint16_t Vmin_Cold_Eol[2];
    uint16_t Vmin_Aging_Offset[2];
    uint16_t Spare_Vmin_Plat_Offset_Hot[2];
    uint16_t Spare_Vmin_Plat_Offset_Cold[2];
    uint16_t VcBtcFixedVminAgingOffset[2];
    uint16_t VcBtcVmin2PsmDegrationGb[2];
    uint32_t VcBtcPsmA[2];
    uint32_t VcBtcPsmB[2];
    uint32_t VcBtcVminA[2];
    uint32_t VcBtcVminB[2];
    uint8_t PerPartVminEnabled[2];
    uint8_t VcBtcEnabled[2];
    uint16_t SocketPowerLimitAcTau[4];
    uint16_t SocketPowerLimitDcTau[4];
    QuadraticInt Vmin_droop;
    uint32_t SpareVmin[9];
    DpmDescriptor DpmDescriptorTable[kPpClkCount];
    uint16_t FreqTableGfx[16];
    uint16_t FreqTableVclk[8];
    uint16_t FreqTableDclk[8];
    uint16_t FreqTableSocclk[8];
    uint16_t FreqTableUclk[4];
    uint16_t FreqTableDispclk[8];
    uint16_t FreqTableDppClk[8];
    uint16_t FreqTableDprefclk[8];
    uint16_t FreqTableDcfclk[8];
    uint16_t FreqTableDtbclk[8];
    uint16_t FreqTableFclk[8];
    uint32_t DcModeMaxFreq[kPpClkCount];
    uint16_t Mp0clkFreq[2];
    uint16_t Mp0DpmVoltage[2];
    uint8_t GfxclkSpare[2];
    uint16_t GfxclkFreqCap;
    uint16_t GfxclkFgfxoffEntry;
    uint16_t GfxclkFgfxoffExitImu;
    uint16_t GfxclkFgfxoffExitRlc;
    uint16_t GfxclkThrottleClock;
    uint8_t EnableGfxPowerStagesGpio;
    uint8_t GfxIdlePadding;
    uint8_t SmsRepairWRCKClkDivEn;
    uint8_t SmsRepairWRCKClkDivVal;
    uint8_t GfxOffEntryEarlyMGCGEn;
    uint8_t GfxOffEntryForceCGCGEn;
    uint8_t GfxOffEntryForceCGCGDelayEn;
    uint8_t GfxOffEntryForceCGCGDelayVal;
    uint16_t GfxclkFreqGfxUlv;
    uint8_t GfxIdlePadding2[2];
    uint32_t GfxOffEntryHysteresis;
    uint32_t GfxoffSpare[15];
    uint32_t DfllBtcMasterScalerM;
    int32_t DfllBtcMasterScalerB;
    uint32_t DfllBtcSlaveScalerM;
    int32_t DfllBtcSlaveScalerB;
    uint32_t DfllPccAsWaitCtrl;
    uint32_t DfllPccAsStepCtrl;
    uint32_t GfxGpoSpare[10];
    uint16_t DcsGfxOffVoltage;
    uint16_t PaddingDcs;
    uint16_t DcsMinGfxOffTime;
    uint16_t DcsMaxGfxOffTime;
    uint32_t DcsMinCreditAccum;
    uint16_t DcsExitHysteresis;
    uint16_t DcsTimeout;
    uint32_t DcsSpare[14];
    uint16_t ShadowFreqTableUclk[4];
    uint8_t UseStrobeModeOptimizations;
    uint8_t PaddingMem[3];
    uint8_t UclkDpmPstates[4];
    uint8_t FreqTableUclkDiv[4];
    uint16_t MemVmempVoltage[4];
    uint16_t MemVddioVoltage[4];
    uint8_t FclkDpmUPstates[8];
    uint16_t FclkDpmVddU[8];
    uint16_t FclkDpmUSpeed[8];
    uint16_t FclkDpmDisallowPstateFreq;
    uint16_t PaddingFclk;
    uint8_t PcieGenSpeed[3];
    uint8_t PcieLaneCount[3];
    uint16_t LclkFreq[3];
    uint16_t FanStopTemp[kTempCount];
    uint16_t FanStartTemp[kTempCount];
    uint16_t FanGain[kTempCount];
    uint16_t FanGainPadding;
    uint16_t FanPwmMin;
    uint16_t AcousticTargetRpmThreshold;
    uint16_t AcousticLimitRpmThreshold;
    uint16_t FanMaximumRpm;
    uint16_t MGpuAcousticLimitRpmThreshold;
    uint16_t FanTargetGfxclk;
    uint32_t TempInputSelectMask;
    uint8_t FanZeroRpmEnable;
    uint8_t FanTachEdgePerRev;
    uint16_t FanTargetTemperature[kTempCount];
    int16_t FuzzyFan_ErrorSetDelta;
    int16_t FuzzyFan_ErrorRateSetDelta;
    int16_t FuzzyFan_PwmSetDelta;
    uint16_t FuzzyFan_Reserved;
    uint16_t FwCtfLimit[kTempCount];
};

static_assert(offsetof(SkuTablePrefix, Version) == 0x000u, "SkuTable.Version offset");
static_assert(offsetof(SkuTablePrefix, FeaturesToRun) == 0x004u, "SkuTable.FeaturesToRun offset");
static_assert(offsetof(SkuTablePrefix, SocketPowerLimitAc) == 0x010u, "SkuTable.SocketPowerLimitAc offset");
static_assert(offsetof(SkuTablePrefix, TemperatureLimit) == 0x032u, "SkuTable.TemperatureLimit offset");
static_assert(offsetof(SkuTablePrefix, HwCtfTempLimit) == 0x04Cu, "SkuTable.HwCtfTempLimit offset");
static_assert(offsetof(SkuTablePrefix, DpmDescriptorTable) == 0x10Cu, "SkuTable.DpmDescriptor offset");
static_assert(offsetof(SkuTablePrefix, TempInputSelectMask) % 4u == 0u, "SkuTable.TempInputSelectMask alignment");
static_assert(offsetof(SkuTablePrefix, FwCtfLimit) + sizeof(uint16_t) * kTempCount == 1402u,
              "SkuTablePrefix zero internal padding check");

} // namespace wire

struct Transport {
    void *ctx = nullptr;
    int (*send)(void *ctx, uint32_t msg, uint32_t arg, uint32_t *out, uint32_t *resp) = nullptr;
    uint32_t (*readDword)(void *ctx, uint32_t byteOffset) = nullptr;
    uint64_t driverDramMc = 0u;
    int timeoutErrno = -1;
};

struct MetricsSnapshot {
    bool smuTimedOut = false;
    bool valid = false;
    bool ifVersionMatch = false;
    int32_t metricsRc = -1;
    int32_t ifVersionRc = -1;
    int32_t featuresLoRc = -1;
    int32_t featuresHiRc = -1;

    uint32_t driverIfVersion = 0u;
    uint32_t runningFeaturesLo = 0u;
    uint32_t runningFeaturesHi = 0u;
    uint32_t metricsCounter = 0u;
    uint32_t throttlerMask = 0u;

    uint32_t currClockMhz[kPpClkCount]{};
    uint16_t avgGfxclkTargetMhz = 0u;
    uint16_t avgGfxclkPreDsMhz = 0u;
    uint16_t avgGfxclkPostDsMhz = 0u;
    uint16_t avgUclkPreDsMhz = 0u;
    uint16_t avgUclkPostDsMhz = 0u;
    uint16_t avgFclkPreDsMhz = 0u;

    uint16_t gfxActivityPct = 0u;
    uint16_t uclkActivityPct = 0u;
    uint16_t vcn0ActivityPct = 0u;
    uint16_t vcn1ActivityPct = 0u;
    uint16_t avgSocketPowerW = 0u;
    uint16_t avgBoardPowerW = 0u;
    uint16_t avgVoltageMv[kSviPlaneCount]{};
    uint16_t avgTempC[kTempCount]{};
    uint16_t avgTempFanIntakeC = 0u;

    uint16_t avgFanRpm = 0u;
    uint8_t avgFanPwmPct = 0u;
    uint8_t pcieRate = 0u;
    uint8_t pcieWidth = 0u;
};

struct StaticTablesSnapshot {
    bool smuTimedOut = false;
    bool pptableValid = false;
    bool overdriveValid = false;
    int32_t pptableRc = -1;
    int32_t overdriveRc = -1;

    // ComboPPTable header + SkuTable thermal/fan/power baseline
    uint16_t ppFormatId = 0u;
    uint16_t ppTableSize = 0u;
    uint16_t ppSwShutdownTempC = 0u;
    uint8_t ppFormatRev = 0u;
    uint8_t ppTableRev = 0u;

    uint32_t skuVersion = 0u;
    uint16_t pptLimitAcW = 0u;
    uint16_t tempLimitEdgeC = 0u;
    uint16_t tempLimitHotspotC = 0u;
    uint16_t tempLimitMemC = 0u;
    uint16_t hwCtfLimitC = 0u;
    uint16_t fanStopTempEdgeC = 0u;
    uint16_t fanStartTempEdgeC = 0u;
    uint16_t fanStopTempHotspotC = 0u;
    uint16_t fanStartTempHotspotC = 0u;
    uint16_t fanPwmMin = 0u;
    uint16_t acousticTargetRpm = 0u;
    uint16_t acousticLimitRpm = 0u;
    uint16_t fanMaxRpm = 0u;
    uint8_t fanZeroRpmEnable = 0u;
    uint16_t fanTargetTempEdgeC = 0u;
    uint16_t fanTargetTempHotspotC = 0u;

    // OverDriveTable baseline (read-only)
    uint32_t odFeatureCtrlMask = 0u;
    uint8_t odFanLinearPwmPoints[kNumOdFanMaxPoints]{};
    uint8_t odFanLinearTempPoints[kNumOdFanMaxPoints]{};
    uint16_t odFanMinimumPwm = 0u;
    uint16_t odAcousticTargetRpm = 0u;
    uint16_t odAcousticLimitRpm = 0u;
    uint16_t odFanTargetTempC = 0u;
    uint8_t odFanZeroRpmEnable = 0u;
    uint8_t odFanZeroRpmStopTempC = 0u;
    uint8_t odFanMode = 0u;
    uint8_t odMaxOpTempC = 0u;
};

namespace detail {

inline int sendChecked(const Transport &tx, uint32_t msg, uint32_t arg, uint32_t *out, bool &timedOut) {
    if (timedOut || !tx.send) return tx.timeoutErrno;
    uint32_t val = 0u;
    uint32_t resp = 0u;
    const int rc = tx.send(tx.ctx, msg, arg, &val, &resp);
    if (out && rc == 0) *out = val;
    if (rc == tx.timeoutErrno) timedOut = true;
    return rc;
}

inline uint32_t readU32(const Transport &tx, uint32_t byteOffset) {
    if (!tx.readDword) return 0u;
    const uint32_t rem = byteOffset & 3u;
    const uint32_t w0 = tx.readDword(tx.ctx, byteOffset & ~3u);
    if (rem == 0u) return w0;
    const uint32_t w1 = tx.readDword(tx.ctx, (byteOffset & ~3u) + 4u);
    return (w0 >> (rem * 8u)) | (w1 << (32u - rem * 8u));
}

inline uint16_t readU16(const Transport &tx, uint32_t byteOffset) {
    const uint32_t rem = byteOffset & 3u;
    const uint32_t w0 = tx.readDword ? tx.readDword(tx.ctx, byteOffset & ~3u) : 0u;
    if (rem <= 2u) {
        return static_cast<uint16_t>((w0 >> (rem * 8u)) & 0xffffu);
    }
    const uint32_t w1 = tx.readDword ? tx.readDword(tx.ctx, (byteOffset & ~3u) + 4u) : 0u;
    return static_cast<uint16_t>(((w0 >> 24u) & 0xffu) | ((w1 & 0xffu) << 8u));
}

inline uint8_t readU8(const Transport &tx, uint32_t byteOffset) {
    const uint32_t w = readU32(tx, byteOffset & ~3u);
    const uint32_t shift = (byteOffset & 3u) * 8u;
    return static_cast<uint8_t>((w >> shift) & 0xffu);
}

inline int transferTableSmu2Dram(const Transport &tx, uint32_t tableId, bool &timedOut) {
    if (!tx.driverDramMc) return -22;
    const uint32_t hi = static_cast<uint32_t>(tx.driverDramMc >> 32);
    const uint32_t lo = static_cast<uint32_t>(tx.driverDramMc & 0xffffffffu);
    int rc = sendChecked(tx, kMsgSetDriverDramAddrHigh, hi, nullptr, timedOut);
    if (rc != 0 || timedOut) return rc;
    rc = sendChecked(tx, kMsgSetDriverDramAddrLow, lo, nullptr, timedOut);
    if (rc != 0 || timedOut) return rc;
    return sendChecked(tx, kMsgTransferTableSmu2Dram, tableId & 0xffffu, nullptr, timedOut);
}

} // namespace detail

/** Decode SmuMetrics_t from VRAM using callback reads (no large stack struct). */
inline void decodeSmuMetrics(const Transport &tx, MetricsSnapshot &out) {
    using M = wire::SmuMetrics;
    for (uint32_t i = 0; i < kPpClkCount; ++i) {
        out.currClockMhz[i] = detail::readU32(tx, offsetof(M, CurrClock) + i * 4u);
    }
    out.avgGfxclkTargetMhz = detail::readU16(tx, offsetof(M, AverageGfxclkFrequencyTarget));
    out.avgGfxclkPreDsMhz = detail::readU16(tx, offsetof(M, AverageGfxclkFrequencyPreDs));
    out.avgGfxclkPostDsMhz = detail::readU16(tx, offsetof(M, AverageGfxclkFrequencyPostDs));
    out.avgFclkPreDsMhz = detail::readU16(tx, offsetof(M, AverageFclkFrequencyPreDs));
    out.avgUclkPreDsMhz = detail::readU16(tx, offsetof(M, AverageMemclkFrequencyPreDs));
    out.avgUclkPostDsMhz = detail::readU16(tx, offsetof(M, AverageMemclkFrequencyPostDs));
    out.metricsCounter = detail::readU32(tx, offsetof(M, MetricsCounter));

    for (uint32_t i = 0; i < kSviPlaneCount; ++i) {
        out.avgVoltageMv[i] = detail::readU16(tx, offsetof(M, AvgVoltage) + i * 2u);
    }
    out.gfxActivityPct = detail::readU16(tx, offsetof(M, AverageGfxActivity));
    out.uclkActivityPct = detail::readU16(tx, offsetof(M, AverageUclkActivity));
    out.vcn0ActivityPct = detail::readU16(tx, offsetof(M, Vcn0ActivityPercentage));
    out.vcn1ActivityPct = detail::readU16(tx, offsetof(M, Vcn1ActivityPercentage));

    out.avgSocketPowerW = detail::readU16(tx, offsetof(M, AverageSocketPower));
    out.avgBoardPowerW = detail::readU16(tx, offsetof(M, AverageTotalBoardPower));

    for (uint32_t i = 0; i < kTempCount; ++i) {
        out.avgTempC[i] = detail::readU16(tx, offsetof(M, AvgTemperature) + i * 2u);
    }
    out.avgTempFanIntakeC = detail::readU16(tx, offsetof(M, AvgTemperatureFanIntake));

    out.pcieRate = detail::readU8(tx, offsetof(M, PcieRate));
    out.pcieWidth = detail::readU8(tx, offsetof(M, PcieWidth));
    out.avgFanPwmPct = detail::readU8(tx, offsetof(M, AvgFanPwm));
    out.avgFanRpm = detail::readU16(tx, offsetof(M, AvgFanRpm));

    uint32_t mask = 0u;
    for (uint32_t i = 0; i < kThrottlerCount; ++i) {
        if (detail::readU8(tx, offsetof(M, ThrottlingPercentage) + i) != 0u) {
            mask |= (1u << i);
        }
    }
    out.throttlerMask = mask;
}

/** Decode ComboPPTable header and SkuTable thermal/fan/power limits. */
inline bool decodeComboPptable(const Transport &tx, StaticTablesSnapshot &out) {
    // smu_13_0_7_powerplay_table packed header offsets:
    //   0x02: format_revision (u8), 0x04: table_revision (u8), 0x06: table_size (u16),
    //   0x10: format_id (u16), 0x1D: software_shutdown_temp (u16).
    out.ppFormatRev = detail::readU8(tx, 0x02u);
    out.ppTableRev = detail::readU8(tx, 0x04u);
    out.ppTableSize = detail::readU16(tx, 0x06u);
    out.ppFormatId = detail::readU16(tx, 0x10u);
    out.ppSwShutdownTempC = detail::readU16(tx, 0x1Du);

    if (out.ppFormatRev == 0u || out.ppFormatRev == 0xffu ||
        out.ppFormatId == 0u || out.ppFormatId == 0xffffu ||
        out.ppTableSize < kMinPpTableOffset ||
        out.ppTableSize > kMaxPpTableOffset) {
        return false;
    }

    using S = wire::SkuTablePrefix;
    const uint32_t base = out.ppTableSize;
    out.skuVersion = detail::readU32(tx, base + offsetof(S, Version));
    out.pptLimitAcW = detail::readU16(tx, base + offsetof(S, SocketPowerLimitAc));
    out.tempLimitEdgeC = detail::readU16(tx, base + offsetof(S, TemperatureLimit) + kTempEdge * 2u);
    out.tempLimitHotspotC = detail::readU16(tx, base + offsetof(S, TemperatureLimit) + kTempHotspot * 2u);
    out.tempLimitMemC = detail::readU16(tx, base + offsetof(S, TemperatureLimit) + kTempMem * 2u);
    out.hwCtfLimitC = detail::readU16(tx, base + offsetof(S, HwCtfTempLimit));
    out.fanStopTempEdgeC = detail::readU16(tx, base + offsetof(S, FanStopTemp) + kTempEdge * 2u);
    out.fanStartTempEdgeC = detail::readU16(tx, base + offsetof(S, FanStartTemp) + kTempEdge * 2u);
    out.fanStopTempHotspotC = detail::readU16(tx, base + offsetof(S, FanStopTemp) + kTempHotspot * 2u);
    out.fanStartTempHotspotC = detail::readU16(tx, base + offsetof(S, FanStartTemp) + kTempHotspot * 2u);
    out.fanPwmMin = detail::readU16(tx, base + offsetof(S, FanPwmMin));
    out.acousticTargetRpm = detail::readU16(tx, base + offsetof(S, AcousticTargetRpmThreshold));
    out.acousticLimitRpm = detail::readU16(tx, base + offsetof(S, AcousticLimitRpmThreshold));
    out.fanMaxRpm = detail::readU16(tx, base + offsetof(S, FanMaximumRpm));
    out.fanZeroRpmEnable = detail::readU8(tx, base + offsetof(S, FanZeroRpmEnable));
    out.fanTargetTempEdgeC = detail::readU16(tx, base + offsetof(S, FanTargetTemperature) + kTempEdge * 2u);
    out.fanTargetTempHotspotC = detail::readU16(tx, base + offsetof(S, FanTargetTemperature) + kTempHotspot * 2u);
    return true;
}

/** Decode OverDriveTable_t fan curve and acoustic settings (read-only). */
inline void decodeOverDriveTable(const Transport &tx, StaticTablesSnapshot &out) {
    using O = wire::OverDriveTable;
    out.odFeatureCtrlMask = detail::readU32(tx, offsetof(O, FeatureCtrlMask));
    for (uint32_t i = 0; i < kNumOdFanMaxPoints; ++i) {
        out.odFanLinearPwmPoints[i] = detail::readU8(tx, offsetof(O, FanLinearPwmPoints) + i);
        out.odFanLinearTempPoints[i] = detail::readU8(tx, offsetof(O, FanLinearTempPoints) + i);
    }
    out.odFanMinimumPwm = detail::readU16(tx, offsetof(O, FanMinimumPwm));
    out.odAcousticTargetRpm = detail::readU16(tx, offsetof(O, AcousticTargetRpmThreshold));
    out.odAcousticLimitRpm = detail::readU16(tx, offsetof(O, AcousticLimitRpmThreshold));
    out.odFanTargetTempC = detail::readU16(tx, offsetof(O, FanTargetTemperature));
    out.odFanZeroRpmEnable = detail::readU8(tx, offsetof(O, FanZeroRpmEnable));
    out.odFanZeroRpmStopTempC = detail::readU8(tx, offsetof(O, FanZeroRpmStopTemp));
    out.odFanMode = detail::readU8(tx, offsetof(O, FanMode));
    out.odMaxOpTempC = detail::readU8(tx, offsetof(O, MaxOpTemp));
}

/** Query live SMU metrics, running features, and optionally driver IF version. */
inline MetricsSnapshot queryMetrics(const Transport &tx, uint32_t cachedDriverIfVersion = 0u) {
    MetricsSnapshot out{};
    if (!tx.send || !tx.readDword || !tx.driverDramMc) return out;

    if (cachedDriverIfVersion != 0u) {
        out.driverIfVersion = cachedDriverIfVersion;
        out.ifVersionRc = 0;
    } else {
        out.ifVersionRc = detail::sendChecked(tx, kMsgGetDriverIfVersion, 0u,
                                              &out.driverIfVersion, out.smuTimedOut);
    }
    out.ifVersionMatch = (out.ifVersionRc == 0 &&
                          out.driverIfVersion >= kMinDriverIfVersion &&
                          out.driverIfVersion <= kMaxDriverIfVersion);

    if (!out.smuTimedOut) {
        out.featuresLoRc = detail::sendChecked(tx, kMsgGetRunningSmuFeaturesLow, 0u,
                                               &out.runningFeaturesLo, out.smuTimedOut);
    }
    if (!out.smuTimedOut) {
        out.featuresHiRc = detail::sendChecked(tx, kMsgGetRunningSmuFeaturesHigh, 0u,
                                               &out.runningFeaturesHi, out.smuTimedOut);
    }
    if (!out.smuTimedOut) {
        out.metricsRc = detail::transferTableSmu2Dram(tx, kTableSmuMetrics, out.smuTimedOut);
        if (!out.smuTimedOut && out.metricsRc == 0) {
            decodeSmuMetrics(tx, out);
            out.valid = true;
        }
    }
    return out;
}

/** Lightweight thermal sample for the GFXCLK governor: one table transfer + one VRAM read. */
inline bool queryHotspotTempC(const Transport &tx, uint32_t &outHotspotC, bool &outTimedOut) {
    outHotspotC = 0u;
    outTimedOut = false;
    if (!tx.send || !tx.readDword || !tx.driverDramMc) return false;
    const int32_t rc = detail::transferTableSmu2Dram(tx, kTableSmuMetrics, outTimedOut);
    if (outTimedOut || rc != 0) return false;
    using M = wire::SmuMetrics;
    outHotspotC = detail::readU16(tx, offsetof(M, AvgTemperature) + kTempHotspot * 2u);
    return true;
}

/** Lightweight full metrics sample for the governor + Activity Monitor cache: same single
 *  TransferTableSmu2Dram(kTableSmuMetrics) message, decoding clocks/temps/power/fan from VRAM. */
inline bool queryGovernorMetrics(const Transport &tx, MetricsSnapshot &out) {
    out = MetricsSnapshot{};
    if (!tx.send || !tx.readDword || !tx.driverDramMc) return false;
    out.metricsRc = detail::transferTableSmu2Dram(tx, kTableSmuMetrics, out.smuTimedOut);
    if (out.smuTimedOut || out.metricsRc != 0) return false;
    decodeSmuMetrics(tx, out);
    out.valid = true;
    return true;
}

/** Query ComboPPTable and OverDriveTable read-only baselines. */
inline StaticTablesSnapshot queryStaticTables(const Transport &tx) {
    StaticTablesSnapshot out{};
    if (!tx.send || !tx.readDword || !tx.driverDramMc) return out;

    out.pptableRc = detail::transferTableSmu2Dram(tx, kTableComboPptable, out.smuTimedOut);
    if (!out.smuTimedOut && out.pptableRc == 0) {
        out.pptableValid = decodeComboPptable(tx, out);
    }

    if (!out.smuTimedOut) {
        out.overdriveRc = detail::transferTableSmu2Dram(tx, kTableOverDrive, out.smuTimedOut);
        if (!out.smuTimedOut && out.overdriveRc == 0) {
            decodeOverDriveTable(tx, out);
            out.overdriveValid = true;
        }
    }
    return out;
}

} // namespace smu_telemetry
} // namespace rn_navi33

#endif
