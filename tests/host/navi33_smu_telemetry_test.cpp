// SPDX-License-Identifier: BSD-3-Clause
// Host unit tests for Navi 33 SMU 13.0.7 read-only telemetry parser & transport.
#include <assert.h>
#include <cstdio>
#include <cstring>
#include <vector>

#include "navi33_smu_telemetry.h"

namespace {

using namespace rn_navi33::smu_telemetry;

struct Call {
    uint32_t msg;
    uint32_t arg;
};

struct MockSmuTelemetry {
    std::vector<Call> calls;
    std::vector<uint8_t> vram;

    uint32_t driverIfVersion = kExpectedDriverIfVersion;
    int ifVersionRc = 0;
    uint32_t runningLo = (1u << kFeatDpmGfxclk) | (1u << kFeatDpmUclk) | (1u << kFeatFanControl);
    uint32_t runningHi = (1u << (kFeatMemTempRead - 32u));
    int featuresLoRc = 0;
    int featuresHiRc = 0;

    int setAddrHiRc = 0;
    int setAddrLoRc = 0;
    int transferMetricsRc = 0;
    int transferPptableRc = 0;
    int transferOverdriveRc = 0;

    int failAtCallIndex = -1;
    int failRc = -60;

    uint64_t lastDramAddr = 0u;
    uint32_t dramAddrHi = 0u;
    uint32_t dramAddrLo = 0u;

    std::vector<uint8_t> metricsBlob;
    std::vector<uint8_t> pptableBlob;
    std::vector<uint8_t> overdriveBlob;

    MockSmuTelemetry()
        : vram(0x20000u, 0u),
          metricsBlob(sizeof(wire::SmuMetrics), 0u),
          pptableBlob(0x340u + sizeof(wire::SkuTablePrefix), 0u),
          overdriveBlob(sizeof(wire::OverDriveTable), 0u) {}

    template <typename T>
    void writeBlob(std::vector<uint8_t> &buf, size_t off, T val) {
        assert(off + sizeof(T) <= buf.size());
        std::memcpy(buf.data() + off, &val, sizeof(T));
    }

    void populateDefaults() {
        using M = wire::SmuMetrics;
        writeBlob<uint32_t>(metricsBlob, offsetof(M, CurrClock) + kClkGfx * 4u, 712u);
        writeBlob<uint32_t>(metricsBlob, offsetof(M, CurrClock) + kClkSoc * 4u, 960u);
        writeBlob<uint32_t>(metricsBlob, offsetof(M, CurrClock) + kClkUclk * 4u, 1125u);
        writeBlob<uint32_t>(metricsBlob, offsetof(M, CurrClock) + kClkFclk * 4u, 1800u);
        writeBlob<uint32_t>(metricsBlob, offsetof(M, CurrClock) + kClkDclk0 * 4u, 450u);
        writeBlob<uint32_t>(metricsBlob, offsetof(M, CurrClock) + kClkVclk0 * 4u, 600u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageGfxclkFrequencyTarget), 800u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageGfxclkFrequencyPreDs), 705u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageGfxclkFrequencyPostDs), 120u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageFclkFrequencyPreDs), 1795u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageMemclkFrequencyPreDs), 1124u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageMemclkFrequencyPostDs), 1124u);
        writeBlob<uint32_t>(metricsBlob, offsetof(M, MetricsCounter), 0x12345678u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgVoltage) + kSviGfx * 2u, 785u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgVoltage) + kSviSoc * 2u, 820u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgVoltage) + kSviVmemp * 2u, 1250u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageGfxActivity), 14u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageUclkActivity), 8u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, Vcn0ActivityPercentage), 3u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, Vcn1ActivityPercentage), 0u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageSocketPower), 34u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AverageTotalBoardPower), 41u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperature) + kTempEdge * 2u, 46u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperature) + kTempHotspot * 2u, 54u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperature) + kTempMem * 2u, 58u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperature) + kTempVrGfx * 2u, 49u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperature) + kTempVrMem0 * 2u, 48u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperature) + kTempVrMem1 * 2u, 47u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperature) + kTempVrSoc * 2u, 45u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgTemperatureFanIntake), 32u);
        writeBlob<uint8_t>(metricsBlob, offsetof(M, PcieRate), 4u);
        writeBlob<uint8_t>(metricsBlob, offsetof(M, PcieWidth), 8u);
        writeBlob<uint8_t>(metricsBlob, offsetof(M, AvgFanPwm), 42u);
        writeBlob<uint16_t>(metricsBlob, offsetof(M, AvgFanRpm), 1450u);
        writeBlob<uint8_t>(metricsBlob, offsetof(M, ThrottlingPercentage) + 1u, 10u);
        writeBlob<uint8_t>(metricsBlob, offsetof(M, ThrottlingPercentage) + 16u, 5u);

        // ComboPPTable packed header + SkuTablePrefix at 0x340
        writeBlob<uint8_t>(pptableBlob, 0x02u, kExpectedPpTableFormatRev);
        writeBlob<uint8_t>(pptableBlob, 0x04u, 2u);
        writeBlob<uint16_t>(pptableBlob, 0x06u, 0x340u);
        writeBlob<uint16_t>(pptableBlob, 0x10u, kExpectedPpTableFormatId);
        writeBlob<uint16_t>(pptableBlob, 0x1Du, 105u);
        using S = wire::SkuTablePrefix;
        const size_t sBase = 0x340u;
        writeBlob<uint32_t>(pptableBlob, sBase + offsetof(S, Version), 0x00270001u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, SocketPowerLimitAc), 165u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, TemperatureLimit) + kTempEdge * 2u, 100u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, TemperatureLimit) + kTempHotspot * 2u, 110u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, TemperatureLimit) + kTempMem * 2u, 108u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, HwCtfTempLimit), 118u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanStopTemp) + kTempEdge * 2u, 50u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanStartTemp) + kTempEdge * 2u, 60u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanStopTemp) + kTempHotspot * 2u, 55u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanStartTemp) + kTempHotspot * 2u, 65u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanPwmMin), 25u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, AcousticTargetRpmThreshold), 1650u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, AcousticLimitRpmThreshold), 2400u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanMaximumRpm), 3200u);
        writeBlob<uint8_t>(pptableBlob, sBase + offsetof(S, FanZeroRpmEnable), 1u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanTargetTemperature) + kTempEdge * 2u, 78u);
        writeBlob<uint16_t>(pptableBlob, sBase + offsetof(S, FanTargetTemperature) + kTempHotspot * 2u, 88u);

        // OverDriveTable
        using O = wire::OverDriveTable;
        writeBlob<uint32_t>(overdriveBlob, offsetof(O, FeatureCtrlMask), 0x038Du);
        for (uint8_t i = 0; i < kNumOdFanMaxPoints; ++i) {
            writeBlob<uint8_t>(overdriveBlob, offsetof(O, FanLinearPwmPoints) + i, static_cast<uint8_t>(25u + i * 12u));
            writeBlob<uint8_t>(overdriveBlob, offsetof(O, FanLinearTempPoints) + i, static_cast<uint8_t>(45u + i * 10u));
        }
        writeBlob<uint16_t>(overdriveBlob, offsetof(O, FanMinimumPwm), 28u);
        writeBlob<uint16_t>(overdriveBlob, offsetof(O, AcousticTargetRpmThreshold), 1650u);
        writeBlob<uint16_t>(overdriveBlob, offsetof(O, AcousticLimitRpmThreshold), 2400u);
        writeBlob<uint16_t>(overdriveBlob, offsetof(O, FanTargetTemperature), 85u);
        writeBlob<uint8_t>(overdriveBlob, offsetof(O, FanZeroRpmEnable), 1u);
        writeBlob<uint8_t>(overdriveBlob, offsetof(O, FanZeroRpmStopTemp), 52u);
        writeBlob<uint8_t>(overdriveBlob, offsetof(O, FanMode), 0u);
        writeBlob<uint8_t>(overdriveBlob, offsetof(O, MaxOpTemp), 95u);
    }

    static int sendStub(void *ctx, uint32_t msg, uint32_t arg, uint32_t *out, uint32_t *resp) {
        return static_cast<MockSmuTelemetry *>(ctx)->handleSend(msg, arg, out, resp);
    }

    static uint32_t readStub(void *ctx, uint32_t byteOffset) {
        const auto *self = static_cast<const MockSmuTelemetry *>(ctx);
        if (byteOffset + 4u > self->vram.size()) return 0xffffffffu;
        uint32_t w = 0u;
        std::memcpy(&w, self->vram.data() + byteOffset, sizeof(w));
        return w;
    }

    int handleSend(uint32_t msg, uint32_t arg, uint32_t *out, uint32_t *resp) {
        const int idx = static_cast<int>(calls.size());
        calls.push_back({msg, arg});
        if (resp) *resp = 1u;
        if (failAtCallIndex == idx) {
            if (resp) *resp = 0u;
            return failRc;
        }
        switch (msg) {
        case kMsgGetDriverIfVersion:
            if (out) *out = driverIfVersion;
            return ifVersionRc;
        case kMsgGetRunningSmuFeaturesLow:
            if (out) *out = runningLo;
            return featuresLoRc;
        case kMsgGetRunningSmuFeaturesHigh:
            if (out) *out = runningHi;
            return featuresHiRc;
        case kMsgSetDriverDramAddrHigh:
            dramAddrHi = arg;
            return setAddrHiRc;
        case kMsgSetDriverDramAddrLow:
            dramAddrLo = arg;
            lastDramAddr = (static_cast<uint64_t>(dramAddrHi) << 32) | dramAddrLo;
            return setAddrLoRc;
        case kMsgTransferTableSmu2Dram: {
            const uint32_t tableId = arg & 0xffffu;
            if (tableId == kTableSmuMetrics) {
                if (transferMetricsRc != 0) return transferMetricsRc;
                std::memcpy(vram.data(), metricsBlob.data(), metricsBlob.size());
                return 0;
            }
            if (tableId == kTableComboPptable) {
                if (transferPptableRc != 0) return transferPptableRc;
                std::memcpy(vram.data(), pptableBlob.data(), pptableBlob.size());
                return 0;
            }
            if (tableId == kTableOverDrive) {
                if (transferOverdriveRc != 0) return transferOverdriveRc;
                std::memcpy(vram.data(), overdriveBlob.data(), overdriveBlob.size());
                return 0;
            }
            return -95;
        }
        default:
            return -95;
        }
    }

    Transport transport() {
        return Transport{
            this,
            &MockSmuTelemetry::sendStub,
            &MockSmuTelemetry::readStub,
            0x800C300000ull,
            -60,
        };
    }
};

void testFullTelemetryDecode() {
    MockSmuTelemetry smu;
    smu.populateDefaults();

    const MetricsSnapshot m = queryMetrics(smu.transport());
    assert(!m.smuTimedOut);
    assert(m.valid);
    assert(m.ifVersionMatch);
    assert(m.driverIfVersion == kExpectedDriverIfVersion);
    assert(m.runningFeaturesLo == smu.runningLo);
    assert(m.runningFeaturesHi == smu.runningHi);
    assert(m.currClockMhz[kClkGfx] == 712u);
    assert(m.currClockMhz[kClkSoc] == 960u);
    assert(m.currClockMhz[kClkUclk] == 1125u);
    assert(m.currClockMhz[kClkFclk] == 1800u);
    assert(m.currClockMhz[kClkDclk0] == 450u);
    assert(m.currClockMhz[kClkVclk0] == 600u);
    assert(m.avgGfxclkTargetMhz == 800u);
    assert(m.avgGfxclkPreDsMhz == 705u);
    assert(m.avgGfxclkPostDsMhz == 120u);
    assert(m.avgUclkPreDsMhz == 1124u);
    assert(m.avgUclkPostDsMhz == 1124u);
    assert(m.avgFclkPreDsMhz == 1795u);
    assert(m.metricsCounter == 0x12345678u);
    assert(m.avgVoltageMv[kSviGfx] == 785u);
    assert(m.avgVoltageMv[kSviSoc] == 820u);
    assert(m.avgVoltageMv[kSviVmemp] == 1250u);
    assert(m.gfxActivityPct == 14u);
    assert(m.uclkActivityPct == 8u);
    assert(m.vcn0ActivityPct == 3u);
    assert(m.vcn1ActivityPct == 0u);
    assert(m.avgSocketPowerW == 34u);
    assert(m.avgBoardPowerW == 41u);
    assert(m.avgTempC[kTempEdge] == 46u);
    assert(m.avgTempC[kTempHotspot] == 54u);
    assert(m.avgTempC[kTempMem] == 58u);
    assert(m.avgTempC[kTempVrGfx] == 49u);
    assert(m.avgTempC[kTempVrMem0] == 48u);
    assert(m.avgTempC[kTempVrMem1] == 47u);
    assert(m.avgTempC[kTempVrSoc] == 45u);
    assert(m.avgTempFanIntakeC == 32u);
    assert(m.pcieRate == 4u && m.pcieWidth == 8u);
    assert(m.avgFanPwmPct == 42u);
    assert(m.avgFanRpm == 1450u);
    assert(m.throttlerMask == ((1u << 1u) | (1u << 16u)));
    assert(smu.lastDramAddr == 0x800C300000ull);
    assert(smu.calls.size() == 6u);

    // Cached driver IF version skips GetDriverIfVersion command.
    smu.calls.clear();
    const MetricsSnapshot mCached = queryMetrics(smu.transport(), kExpectedDriverIfVersion);
    assert(mCached.valid && mCached.ifVersionMatch);
    assert(smu.calls.size() == 5u);
    assert(smu.calls[0].msg == kMsgGetRunningSmuFeaturesLow);

    const StaticTablesSnapshot st = queryStaticTables(smu.transport());
    assert(!st.smuTimedOut);
    assert(st.pptableValid && st.pptableRc == 0);
    assert(st.overdriveValid && st.overdriveRc == 0);
    assert(st.ppFormatRev == kExpectedPpTableFormatRev);
    assert(st.ppFormatId == kExpectedPpTableFormatId);
    assert(st.ppTableSize == 0x340u);
    assert(st.ppSwShutdownTempC == 105u);
    assert(st.skuVersion == 0x00270001u);
    assert(st.pptLimitAcW == 165u);
    assert(st.tempLimitEdgeC == 100u && st.tempLimitHotspotC == 110u && st.tempLimitMemC == 108u);
    assert(st.hwCtfLimitC == 118u);
    assert(st.fanStopTempEdgeC == 50u && st.fanStartTempEdgeC == 60u);
    assert(st.fanStopTempHotspotC == 55u && st.fanStartTempHotspotC == 65u);
    assert(st.fanPwmMin == 25u && st.acousticTargetRpm == 1650u && st.acousticLimitRpm == 2400u && st.fanMaxRpm == 3200u);
    assert(st.fanZeroRpmEnable == 1u);
    assert(st.fanTargetTempEdgeC == 78u && st.fanTargetTempHotspotC == 88u);

    assert(st.odFeatureCtrlMask == 0x038Du);
    assert(st.odFanLinearPwmPoints[0] == 25u && st.odFanLinearPwmPoints[5] == 85u);
    assert(st.odFanLinearTempPoints[0] == 45u && st.odFanLinearTempPoints[5] == 95u);
    assert(st.odFanMinimumPwm == 28u && st.odAcousticTargetRpm == 1650u && st.odAcousticLimitRpm == 2400u);
    assert(st.odFanTargetTempC == 85u);
    assert(st.odFanZeroRpmEnable == 1u && st.odFanZeroRpmStopTempC == 52u);
    assert(st.odFanMode == 0u && st.odMaxOpTempC == 95u);
}

void testErrorAndQuarantineHandling() {
    // 1. Live RX 7600 PMFW 0x00526000 reports driver_if=0x40 and ComboPPTable format_rev=22, format_id=0x87.
    MockSmuTelemetry rx7600;
    rx7600.populateDefaults();
    rx7600.driverIfVersion = 0x40u;
    rx7600.writeBlob<uint8_t>(rx7600.pptableBlob, 0x02u, 22u);
    rx7600.writeBlob<uint16_t>(rx7600.pptableBlob, 0x10u, 0x87u);
    const MetricsSnapshot mRx = queryMetrics(rx7600.transport());
    assert(!mRx.smuTimedOut && mRx.valid && mRx.ifVersionMatch && mRx.driverIfVersion == 0x40u);
    const StaticTablesSnapshot stRx = queryStaticTables(rx7600.transport());
    assert(!stRx.smuTimedOut && stRx.pptableValid && stRx.ppFormatRev == 22u && stRx.ppFormatId == 0x87u);
    assert(stRx.pptLimitAcW == 165u && stRx.fanMaxRpm == 3200u);

    // 2. Out-of-range Driver IF version flags ifVersionMatch=false without failing metrics transfer.
    MockSmuTelemetry mismatch;
    mismatch.populateDefaults();
    mismatch.driverIfVersion = 0x34u;
    const MetricsSnapshot m1 = queryMetrics(mismatch.transport());
    assert(!m1.smuTimedOut && m1.valid && !m1.ifVersionMatch && m1.driverIfVersion == 0x34u);

    // 3. Zero/all-ones ComboPPTable magic marks pptableValid=false while still transferring OverDriveTable.
    MockSmuTelemetry badPp;
    badPp.populateDefaults();
    badPp.writeBlob<uint8_t>(badPp.pptableBlob, 0x02u, 0u);
    const StaticTablesSnapshot st1 = queryStaticTables(badPp.transport());
    assert(!st1.smuTimedOut && !st1.pptableValid && st1.overdriveValid);

    // 3. Unsupported OverDriveTable (-95) leaves pptableValid=true and overdriveValid=false.
    MockSmuTelemetry noOd;
    noOd.populateDefaults();
    noOd.transferOverdriveRc = -95;
    const StaticTablesSnapshot st2 = queryStaticTables(noOd.transport());
    assert(!st2.smuTimedOut && st2.pptableValid && !st2.overdriveValid && st2.overdriveRc == -95);

    // 4. Timeout during SetDriverDramAddrHigh aborts immediately with no further calls.
    MockSmuTelemetry toMetrics;
    toMetrics.populateDefaults();
    toMetrics.failAtCallIndex = 3; // GetDriverIfVersion(0), FeatLo(1), FeatHi(2), SetDramHi(3)
    toMetrics.failRc = -60;
    const MetricsSnapshot mTo = queryMetrics(toMetrics.transport());
    assert(mTo.smuTimedOut && !mTo.valid && toMetrics.calls.size() == 4u);

    // 5. Timeout during ComboPPTable transfer skips OverDriveTable completely.
    MockSmuTelemetry toStatic;
    toStatic.populateDefaults();
    toStatic.failAtCallIndex = 2; // Hi(0), Lo(1), TransferCombo(2)
    toStatic.failRc = -60;
    const StaticTablesSnapshot stTo = queryStaticTables(toStatic.transport());
    assert(stTo.smuTimedOut && !stTo.pptableValid && !stTo.overdriveValid && toStatic.calls.size() == 3u);
}

} // namespace

int main() {
    testFullTelemetryDecode();
    testErrorAndQuarantineHandling();
    std::printf("navi33_smu_telemetry: ok\n");
    return 0;
}
