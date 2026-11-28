// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// The mode change of the Navi 33 (DCN 3.2.1), the pure part: which output is lit, where the mailbox of the
// display firmware is, which modes the link carries, what the registers of the pipe have to hold for a mode,
// and the bytes of the firmware commands. No kernel headers; the probe and tests/host/navi33_modeset_test.cpp
// share it.
//
// The pipe of this card is lit by the firmware of the machine (GOP), not by this driver, and the display
// firmware (DMCUB) that the GOP started keeps running. A mode change therefore starts from the registers as
// the GOP left them (PipeBaseline) and asks the running DMCUB for the two things only it can do: the PHY PLL
// (SET_PIXEL_CLOCK) and the transmitter (DIG1_TRANSMITTER_CONTROL).
//
// What was measured on the RX 7600 over HDMI, through the laboratory switch (2026-11-22):
//  - inbox1 of the boot DMCUB is in region 4 (DMCUB address 0x80000000), 0x2000 bytes, not in CW4;
//    SCRATCH0 reads 2; the firmware consumes commands written there.
//  - SET_PIXEL_CLOCK (v1.7, 16 bytes, miscinfo 0) moves the pixel clock; with the transmitter left on the
//    picture is lost, so the order is transmitter off, clock, DIG FIFO reset, transmitter on.
//  - DIG1_TRANSMITTER_CONTROL is the 60-byte v1.7 layout; DISABLE and ENABLE were consumed and every DIG and
//    DCCG register came back.
//  - Changing the OTG timing alone on the running pipe (1080p60 to 1080p100) left the OPTC underflowing and
//    the screen black. The sequence the probe runs now (plane blanked, OTG stopped, the HUBP delivery
//    registers rescaled) is the answer to that and is UNVERIFIED on hardware.
//  - Reading DC_I2C_DATA with the I2C engine not owned took the card off the bus. The EDID read of the probe
//    owns the engine first and reads the data register only after a transaction that finished; UNVERIFIED.
// DisplayPort is recognised and refused: nothing of it was ever run on this card.
//
// Register offsets and bit fields are those of Linux dcn_3_2_1_offset.h and dcn_3_2_1_sh_mask.h, the command
// layouts those of dmub_cmd.h and atomfirmware.h (MIT).
#ifndef REDNAVI_NAVI33_MODESET_H
#define REDNAVI_NAVI33_MODESET_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "edid.h"

namespace rn_navi33 {
namespace modeset {

// TMDS limits. Above 340 MHz HDMI 2.0 needs scrambling and the SCDC write that goes with it, which this
// driver does not do, so that is the ceiling whatever the monitor says. A monitor that names no maximum in its
// HDMI data block, and a DVI monitor, get the single-link limit.
constexpr uint32_t kTmdsNoScrambleMaxKhz = 340000u;
constexpr uint32_t kTmdsDefaultMaxKhz = 165000u;
constexpr uint32_t kMinModeWidth = 640u;
constexpr uint32_t kMinModeHeight = 480u;
constexpr uint32_t kMaxModeWidth = 4096u;
constexpr uint32_t kMaxModeHeight = 2160u;
// The VCO behind DENTIST_DISPCLK_CNTL in kHz: 4.3 GHz as in dc/clk_mgr and RedNavi/mode_regs.cpp, which agrees
// with the one Linux capture of this card (divider code 0x2e, 373.9 MHz). The probe never writes the divider:
// a mode whose pixel clock the DISPCLK of the GOP cannot carry is left out of the list.
constexpr uint64_t kDentistVcoKhz = 4300000ull;

// Dword offsets inside the DMU segments.
namespace reg {
// Segment 1 (DCCG)
constexpr uint32_t kDentistDispclkCntl = 0x0064u;
constexpr uint32_t kSymClkEnable[5] = {0x00a0u, 0x00a1u, 0x00a2u, 0x00a3u, 0x00a4u};

// Segment 2: DMCUB
constexpr uint32_t kDmubRegion4OffLo = 0x0196u;
constexpr uint32_t kDmubRegion4OffHi = 0x0197u;
constexpr uint32_t kDmubRegion4Top = 0x01a1u;
constexpr uint32_t kDmubCw4Base = 0x01a9u;
constexpr uint32_t kDmubCw4Top = 0x01b1u;
constexpr uint32_t kDmubCw4OffLo = 0x01bdu;
constexpr uint32_t kDmubCw4OffHi = 0x01beu;
constexpr uint32_t kDmubInbox1Base = 0x01d4u;
constexpr uint32_t kDmubInbox1Size = 0x01d5u;
constexpr uint32_t kDmubInbox1Wptr = 0x01d6u;
constexpr uint32_t kDmubInbox1Rptr = 0x01d7u;
constexpr uint32_t kDmubScratch0 = 0x01e3u;
constexpr uint32_t kDmubCntl = 0x01f6u;

// Segment 2: pipe 0
constexpr uint32_t kVtg0Control = 0x052eu;
constexpr uint32_t kHubpPriViewportDim = 0x05eau;
constexpr uint32_t kHubpSecViewportDim = 0x05eeu;
constexpr uint32_t kHubp0Cntl = 0x05f3u;
constexpr uint32_t kHubpreqPitch = 0x0607u;
constexpr uint32_t kHubpreqSurfaceLow = 0x060au;
constexpr uint32_t kHubpreqSurfaceHigh = 0x060bu;
constexpr uint32_t kHubpreqFlipControl = 0x061bu;
constexpr uint32_t kHubpreqTtuQosWm = 0x0629u;
constexpr uint32_t kHubpreqGlobalTtuCntl = 0x062au;
constexpr uint32_t kHubpreqTtuCntl0 = 0x062bu;
constexpr uint32_t kHubpreqTtuCntl1 = 0x062cu;
constexpr uint32_t kHubpreqBlankOffset0 = 0x0643u;
constexpr uint32_t kHubpreqBlankOffset1 = 0x0644u;
constexpr uint32_t kHubpreqDstDimensions = 0x0645u;
constexpr uint32_t kHubpreqDstAfterScaler = 0x0646u;
constexpr uint32_t kHubpreqVblankParams1 = 0x064au;
constexpr uint32_t kHubpreqVblankParams3 = 0x064cu;
constexpr uint32_t kHubpreqNomParams1 = 0x0652u;
constexpr uint32_t kHubpreqNomParams5 = 0x0656u;
constexpr uint32_t kHubpreqPerLineDelPre = 0x0659u;
constexpr uint32_t kHubpreqPerLineDel = 0x065au;
constexpr uint32_t kHubpreqRefFreqToPix = 0x065cu;
constexpr uint32_t kDsclRecoutSize = 0x0d12u;
constexpr uint32_t kDsclMpcSize = 0x0d13u;
constexpr uint32_t kDsclLbMemoryCtrl = 0x0d15u;
constexpr uint32_t kOptcInputGlobalControl = 0x1acau;
constexpr uint32_t kOtg0HTotal = 0x1b2au;
constexpr uint32_t kOtg0HBlankStartEnd = 0x1b2bu;
constexpr uint32_t kOtg0HSyncA = 0x1b2cu;
constexpr uint32_t kOtg0HSyncACntl = 0x1b2du;
constexpr uint32_t kOtg0VTotal = 0x1b2fu;
constexpr uint32_t kOtg0VBlankStartEnd = 0x1b36u;
constexpr uint32_t kOtg0VSyncA = 0x1b37u;
constexpr uint32_t kOtg0VSyncACntl = 0x1b38u;
constexpr uint32_t kOtg0Control = 0x1b41u;
constexpr uint32_t kOtg0FrameCount = 0x1b4cu;
constexpr uint32_t kOtg0ClockControl = 0x1b85u;
constexpr uint32_t kOtg0VStartup = 0x1b86u;
constexpr uint32_t kOtg0VUpdate = 0x1b87u;
constexpr uint32_t kOtg0VReady = 0x1b88u;

// Segment 2: the I2C engine of the display engine. kDcI2cData is the register whose read took the card off
// the bus (2026-11-22): it is touched only between acquire and release of the engine.
constexpr uint32_t kDcI2cControl = 0x1e98u;
constexpr uint32_t kDcI2cArbitration = 0x1e99u;
constexpr uint32_t kDcI2cSwStatus = 0x1e9bu;
constexpr uint32_t kDcI2cDdcSpeedBase = 0x1ea2u;      // + line * 2
constexpr uint32_t kDcI2cDdcSetupBase = 0x1ea3u;      // + line * 2
constexpr uint32_t kDcI2cTransactionBase = 0x1eaeu;   // + index (0..3)
constexpr uint32_t kDcI2cData = 0x1eb2u;
constexpr uint32_t kDioMemPwrStatus = 0x1eddu;
constexpr uint32_t kDioMemPwrCtrl = 0x1edeu;

// Segment 2: DIG. The stream encoder (front end) in use is DIG0; the link encoder (back end) is DIG0 + n * stride.
constexpr uint32_t kDigStride = 0x0100u;
constexpr uint32_t kDig0FeCntl = 0x208bu;
constexpr uint32_t kDig0FifoCtrl0 = 0x2091u;
constexpr uint32_t kDig0BeCntl = 0x20b1u;
constexpr uint32_t kDig0BeEnCntl = 0x20b2u;
} // namespace reg

// Bit fields the sequences use.
namespace bit {
// DCHUBP_CNTL: the bits that are configuration (the rest is status or write-one-to-act), blank and TTU disable.
constexpr uint32_t kHubpConfigMask = 0x0b00f7f1u;
constexpr uint32_t kHubpBlankEn = 1u << 0;
constexpr uint32_t kHubpNoOutstandingReq = 1u << 1;
constexpr uint32_t kHubpInBlank = 1u << 3;
constexpr uint32_t kHubpTtuDisable = 1u << 12;
constexpr uint32_t kHubpUnderflowStatus = 7u << 28;
constexpr uint32_t kHubpUnderflowClear = 1u << 31;
// OTG_CONTROL
constexpr uint32_t kOtgConfigMask = 0x00307300u;
constexpr uint32_t kOtgMasterEn = 1u << 0;
constexpr uint32_t kOtgDisablePointMask = 3u << 8;
constexpr uint32_t kOtgDisablePointVblank = 3u << 8;
constexpr uint32_t kOtgCurrentMasterEnState = 1u << 16;
constexpr uint32_t kOtgBusy = 1u << 16;                 // OTG_CLOCK_CONTROL
constexpr uint32_t kVtgEnable = 1u << 31;
// OPTC_INPUT_GLOBAL_CONTROL
constexpr uint32_t kOptcConfigMask = 0x00000300u;
constexpr uint32_t kOptcUnderflowOccurredStatus = 1u << 10;
constexpr uint32_t kOptcUnderflowClear = 1u << 12;
constexpr uint32_t kOptcUnderflowOccurredCurrent = 1u << 13;
// DIG_FIFO_CTRL0
constexpr uint32_t kFifoConfigMask = 0x000001ffu;
constexpr uint32_t kFifoEnable = 1u << 0;
constexpr uint32_t kFifoReset = 1u << 1;
constexpr uint32_t kFifoReadStartLevelMask = 0x7cu;
constexpr uint32_t kFifoReadStartLevel7 = 7u << 2;
constexpr uint32_t kFifoResetDone = 1u << 20;
constexpr uint32_t kFifoError = 3u << 28;
// DMCUB
constexpr uint32_t kDmubEnable = 1u << 16;              // DMCUB_CNTL
constexpr uint32_t kDmubMailboxReady = 1u << 1;         // DMCUB_SCRATCH0
// DC_I2C_CONTROL
constexpr uint32_t kI2cGo = 1u << 0;
constexpr uint32_t kI2cSoftReset = 1u << 1;
constexpr uint32_t kI2cSendReset = 1u << 2;
constexpr uint32_t kI2cSwStatusReset = 1u << 3;
constexpr uint32_t kI2cDdcSelectMask = 7u << 8;
constexpr uint32_t kI2cTransactionCountMask = 3u << 20;
// DC_I2C_ARBITRATION
constexpr uint32_t kI2cSwPriorityMask = 3u << 0;
constexpr uint32_t kI2cRegRwCntlStatusMask = 3u << 2;
constexpr uint32_t kI2cRegRwDmcuOnly = 2u << 2;
constexpr uint32_t kI2cNoQueuedSwGo = 1u << 4;
constexpr uint32_t kI2cAbortBits = (1u << 8) | (1u << 12);
constexpr uint32_t kI2cSwUseReq = 1u << 20;
constexpr uint32_t kI2cSwDoneUsing = 1u << 21;
constexpr uint32_t kI2cDmcuUseReq = 1u << 24;
// DC_I2C_SW_STATUS
constexpr uint32_t kI2cSwStatusMask = 3u << 0;
constexpr uint32_t kI2cSwStatusUsedBySw = 1u;
constexpr uint32_t kI2cSwDone = 1u << 2;
constexpr uint32_t kI2cSwFailMask = (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8);
// DC_I2C_DDCn_SETUP
constexpr uint32_t kI2cSetupEnable = 1u << 6;
constexpr uint32_t kI2cSetupDriveAndDelayMask = 0x00ffff83u;
constexpr uint32_t kI2cSetupTimeLimitMask = 0xff000000u;
// DC_I2C_DATA
constexpr uint32_t kI2cDataRead = 1u << 0;
constexpr uint32_t kI2cIndexWrite = 1u << 31;
// DIO_MEM_PWR_CTRL / DIO_MEM_PWR_STATUS
constexpr uint32_t kDioI2cLightSleepForce = 1u << 0;
constexpr uint32_t kDioI2cLightSleepDis = 1u << 1;
constexpr uint32_t kDioI2cMemPwrState = 1u << 0;
} // namespace bit

enum class LinkType : uint8_t {
    Unknown = 0,
    DisplayPort = 1,
    Hdmi = 2,
    Dvi = 3,
};

struct ActiveLink {
    bool valid {false};
    LinkType type {LinkType::Unknown};
    uint8_t dig {0};               // the link encoder (DIG back end) 0..4, which is also the PHY
    uint8_t phyId {0};             // UNIPHY A=0..E=4
    uint8_t hpdSel {0};            // DIG_HPD_SELECT, 0-based
    uint8_t digMode {0};           // DIG_MODE (0 DP, 2 DVI, 3 HDMI)
    uint8_t feMask {1};            // DIG_FE_SOURCE_SELECT: bit n is stream encoder n
    uint8_t ddcLine {0xff};        // I2C line 0..4 of the connector, 0xff when not known
    uint8_t encoderObjId {0x1e};   // ENCODER_OBJECT_ID_INTERNAL_UNIPHY*
    uint8_t pllId {20};            // ATOM_COMBOPHY_PLL0 + PHY
    uint8_t connectorObjId {0x0c}; // 0x0c HDMI_TYPE_A, 0x13 DISPLAYPORT
    uint32_t maxTmdsKhz {kTmdsDefaultMaxKhz};   // the highest TMDS clock the monitor takes
};

// ATOM encoder object ID for PHY A..E (ObjectID.h). Only PHY A was run.
inline uint8_t encoderObjectIdForPhy(uint8_t phyId) {
    if (phyId <= 1) return 0x1eu; // ENCODER_OBJECT_ID_INTERNAL_UNIPHY (A, B)
    if (phyId <= 3) return 0x20u; // ENCODER_OBJECT_ID_INTERNAL_UNIPHY1 (C, D)
    return 0x21u;                 // ENCODER_OBJECT_ID_INTERNAL_UNIPHY2 (E)
}

// The output that is lit, from the registers of link encoder `dig` and of stream encoder 0. The caller reads
// a link encoder only when its SYMCLKx_CLOCK_ENABLE bit 0 is set. The link has to be fed by stream encoder 0
// alone and stream encoder 0 by OTG0: that is the pipe the probe knows.
inline bool decodeActiveDig(uint8_t dig, uint32_t fe0Cntl, uint32_t beCntl, uint32_t beEnCntl, ActiveLink *out) {
    if (!out || dig >= 5) return false;
    if (fe0Cntl == 0xffffffffu || beCntl == 0xffffffffu || beEnCntl == 0xffffffffu) return false;
    if (!(beEnCntl & 1u)) return false;                       // DIG_ENABLE
    if (((beCntl >> 8) & 0x7fu) != 1u) return false;          // DIG_FE_SOURCE_SELECT: stream encoder 0 only
    if ((fe0Cntl & 0x7u) != 0u) return false;                 // DIG_SOURCE_SELECT: OTG0
    const uint8_t mode = static_cast<uint8_t>((beCntl >> 16) & 0x7u);
    const uint8_t hpd = static_cast<uint8_t>((beCntl >> 28) & 0x7u);
    if (hpd > 5) return false;
    ActiveLink l {};
    l.valid = true;
    l.dig = dig;
    l.phyId = dig;
    l.hpdSel = hpd;
    l.digMode = mode;
    l.feMask = 1;
    l.encoderObjId = encoderObjectIdForPhy(l.phyId);
    l.pllId = static_cast<uint8_t>(20u + l.phyId);
    if (mode == 0u || mode == 5u) {
        l.type = LinkType::DisplayPort;
        l.connectorObjId = 0x13u;
    } else if (mode == 3u) {
        l.type = LinkType::Hdmi;
        l.connectorObjId = 0x0cu;
    } else if (mode == 2u) {
        l.type = LinkType::Dvi;
        l.connectorObjId = 0x0cu;
    } else {
        return false;
    }
    *out = l;
    return true;
}

// Whether the probe can change the mode on this kind of link at all.
inline bool linkSwitchable(const ActiveLink &link) {
    return link.valid && (link.type == LinkType::Hdmi || link.type == LinkType::Dvi);
}

// The highest TMDS clock for a monitor: what its HDMI data block names, the single-link limit when it names
// nothing or is DVI, and never above what works without scrambling.
inline uint32_t tmdsLimitKhz(LinkType type, uint32_t edidMaxTmdsMhz) {
    uint32_t khz = kTmdsDefaultMaxKhz;
    if (type == LinkType::Hdmi && edidMaxTmdsMhz) khz = edidMaxTmdsMhz * 1000u;
    return khz > kTmdsNoScrambleMaxKhz ? kTmdsNoScrambleMaxKhz : khz;
}

inline uint32_t pitchPixels(uint32_t width) {
    return (width + 63u) & ~63u;
}

inline uint64_t surfaceBytes(uint32_t width, uint32_t height) {
    const uint64_t raw = static_cast<uint64_t>(pitchPixels(width)) * 4ull * height;
    return (raw + 4095ull) & ~4095ull;
}

// DISPCLK in kHz for a value of DENTIST_DISPCLK_CNTL (the divider table of dc/clk_mgr, in quarter steps).
inline uint32_t dispclkKhz(uint32_t dentist) {
    uint32_t did = (dentist >> 24) & 0x7fu;
    if (did < 0x08u) did = 0x08u;
    uint32_t units;
    if (did < 0x40u) units = 8u + (did - 0x08u);
    else if (did < 0x60u) units = 64u + 2u * (did - 0x40u);
    else if (did < 0x7eu) units = 128u + 4u * (did - 0x60u);
    else units = 248u + 264u * (did - 0x7eu);
    return static_cast<uint32_t>(4ull * kDentistVcoKhz / units);
}

// Whether `link` carries m and its surface fits into maxSurfaceBytes (0: no limit). dispclk is the DISPCLK of
// the pipe in kHz (0: not checked); the pixel clock needs 1.75% of headroom below it, as Linux keeps.
inline bool modeSupportedOnLink(const ActiveLink &link, const rn_mode &m, uint64_t maxSurfaceBytes, uint32_t dispclk = 0) {
    if (!linkSwitchable(link) || !m.pclk_khz || !m.refresh_hz) return false;
    if (m.hactive < kMinModeWidth || m.vactive < kMinModeHeight) return false;
    if (m.hactive > kMaxModeWidth || m.vactive > kMaxModeHeight) return false;
    if (m.htotal <= m.hactive || m.vtotal <= m.vactive) return false;
    if (!m.hsync || !m.vsync) return false;
    if (static_cast<uint32_t>(m.hfp) + m.hsync + m.hbp + m.hactive != m.htotal) return false;
    if (static_cast<uint32_t>(m.vfp) + m.vsync + m.vbp + m.vactive != m.vtotal) return false;
    if (maxSurfaceBytes && surfaceBytes(m.hactive, m.vactive) > maxSurfaceBytes) return false;
    if (dispclk && static_cast<uint64_t>(m.pclk_khz) * 10175ull > static_cast<uint64_t>(dispclk) * 10000ull) return false;
    return m.pclk_khz <= link.maxTmdsKhz && m.pclk_khz <= kTmdsNoScrambleMaxKhz;
}

// Whether a measured timing is the timing of m: same totals and active size, pixel clock within half a percent
// (the pixel clock of the live pipe is worked out from a measured frame period).
inline bool sameTiming(const rn_mode &measured, const rn_mode &m) {
    if (measured.hactive != m.hactive || measured.vactive != m.vactive ||
        measured.htotal != m.htotal || measured.vtotal != m.vtotal) return false;
    const uint32_t a = measured.pclk_khz, b = m.pclk_khz;
    const uint32_t d = a > b ? a - b : b - a;
    return b && static_cast<uint64_t>(d) * 200ull <= b;
}

// The registers of pipe 0 as the GOP left them, with the mode they belong to. Everything a mode needs that the
// display mode library of Linux would compute is scaled from these instead: the GOP does not program the pipe
// the way Linux does, so neither the Linux values nor the Linux formulas hold here.
struct PipeBaseline {
    bool valid {false};
    rn_mode mode {};
    uint32_t dentistDispclk {0};
    uint32_t otgHSyncCntl {0};
    uint32_t otgVSyncCntl {0};
    uint32_t otgVStartup {0};
    uint32_t otgVUpdate {0};
    uint32_t otgVReady {0};
    uint32_t vtgControl {0};
    uint32_t hubpreqPitch {0};
    uint32_t hubpreqBlankOff0 {0};
    uint32_t hubpreqBlankOff1 {0};
    uint32_t hubpreqDstDim {0};
    uint32_t hubpreqDstAfterScaler {0};
    uint32_t hubpreqVblank1 {0};
    uint32_t hubpreqVblank3 {0};
    uint32_t hubpreqNom1 {0};
    uint32_t hubpreqNom5 {0};
    uint32_t hubpreqTtuQosWm {0};
    uint32_t hubpreqGlobalTtuCntl {0};
    uint32_t hubpreqTtuCntl0 {0};
    uint32_t hubpreqTtuCntl1 {0};
    uint32_t hubpreqPerLineDel {0};
    uint32_t hubpreqPerLineDelPre {0};
    uint32_t hubpreqRefToPix {0};
    uint32_t dsclLbCtrl {0};       // read only when the size of the picture changes
};

struct ComputedRegs {
    // OTG0 and its VTG
    uint32_t otgHTotal, otgHBlankStartEnd, otgHSyncA, otgHSyncACntl;
    uint32_t otgVTotal, otgVBlankStartEnd, otgVSyncA, otgVSyncACntl;
    uint32_t otgVStartup, otgVUpdate, otgVReady, vtgControl;
    // The size of the picture (HUBP0, HUBPREQ0, DSCL0)
    uint32_t viewportDim, pitchReg, dsclLbCtrl;
    // The delivery of the plane (HUBPREQ0)
    uint32_t blankOffset0, blankOffset1, dstDimensions, dstAfterScaler;
    uint32_t vblank1, vblank3, nom1, nom5;
    uint32_t ttuQosWm, globalTtuCntl, ttuCntl0, ttuCntl1, perLineDel, perLineDelPre, refFreqToPix;
};

inline uint32_t scaleU32(uint32_t base, uint64_t num, uint64_t den) {
    if (!den) return base;
    const uint64_t v = (static_cast<uint64_t>(base) * num + den / 2) / den;
    return v > 0xffffffffull ? 0xffffffffu : static_cast<uint32_t>(v);
}

inline uint32_t lbPartitions(uint32_t width) {
    const uint32_t p = width ? 20480u / width : 16u;
    return p > 16u ? 16u : (p ? p : 1u);
}

// The registers of pipe 0 for m. Exact: the OTG timing, the VTG, the sizes, the line the blank ends on. Kept
// from the baseline: the start-up line (lowered only when the blank is shorter than it), the width of the
// update pulse, the ready offset. Scaled from the baseline: everything counted in cycles of the reference
// clock, by the time of a line (totals), by the pixel clock, or by the time of the active part of a line, as
// RedNavi/mode_regs.cpp does for the other card. For 1920x1080 at 100 Hz (2080x1099, 228.7 MHz) on the GOP
// 1080p60 baseline this gives the values the laboratory session worked out by hand.
inline ComputedRegs computeModeRegs(const PipeBaseline &b, const rn_mode &m) {
    ComputedRegs r {};
    const uint32_t hBlankEnd = static_cast<uint32_t>(m.hsync) + m.hbp;
    const uint32_t vBlankEnd = static_cast<uint32_t>(m.vsync) + m.vbp;
    const uint32_t vBlankStart = static_cast<uint32_t>(m.vtotal) - m.vfp;
    const uint32_t vBlankLines = static_cast<uint32_t>(m.vtotal) - m.vactive;
    const uint32_t pclk = m.pclk_khz ? m.pclk_khz : 1u;
    const uint32_t basePclk = b.mode.pclk_khz ? b.mode.pclk_khz : pclk;
    const uint32_t baseHtotal = b.mode.htotal ? b.mode.htotal : m.htotal;
    const uint32_t baseHactive = b.mode.hactive ? b.mode.hactive : m.hactive;
    const uint32_t baseHBlankEnd = static_cast<uint32_t>(b.mode.hsync) + b.mode.hbp;
    const uint32_t baseVBlankLines = b.mode.vtotal > b.mode.vactive
        ? static_cast<uint32_t>(b.mode.vtotal) - b.mode.vactive
        : vBlankLines;

    r.otgHTotal = static_cast<uint32_t>(m.htotal) - 1u;
    r.otgHBlankStartEnd = (static_cast<uint32_t>(m.htotal) - m.hfp) | (hBlankEnd << 16);
    r.otgHSyncA = static_cast<uint32_t>(m.hsync) << 16;
    r.otgHSyncACntl = (b.otgHSyncCntl & ~1u) | (m.hsync_pos ? 0u : 1u);
    r.otgVTotal = static_cast<uint32_t>(m.vtotal) - 1u;
    r.otgVBlankStartEnd = vBlankStart | (vBlankEnd << 16);
    r.otgVSyncA = static_cast<uint32_t>(m.vsync) << 16;
    r.otgVSyncACntl = (b.otgVSyncCntl & ~1u) | (m.vsync_pos ? 0u : 1u);
    uint32_t vStartup = b.otgVStartup & 0x3ffu;
    if (!vStartup || vStartup > vBlankLines - 1u) vStartup = vBlankLines > 1u ? vBlankLines - 1u : 1u;
    r.otgVStartup = vStartup;
    r.otgVUpdate = (b.otgVUpdate & 0x03ff0000u) | ((static_cast<uint32_t>(m.htotal) / 4u) & 0xffffu);
    r.otgVReady = b.otgVReady;
    // VTG: the line the vertical counter starts on is the first line of the blank; FP2 is how far the start-up
    // line lies behind the end of the blank (optc1_program_timing).
    const uint32_t fp2 = vStartup > vBlankEnd ? vStartup - vBlankEnd : 0u;
    r.vtgControl = (b.vtgControl & bit::kVtgEnable) | ((vBlankStart & 0x7fffu) << 16) | (fp2 & 0x7fffu);

    r.viewportDim = static_cast<uint32_t>(m.hactive) | (static_cast<uint32_t>(m.vactive) << 16);
    r.pitchReg = (b.hubpreqPitch & 0xffff0000u) | (pitchPixels(m.hactive) - 1u);
    const uint32_t parts = lbPartitions(m.hactive);
    r.dsclLbCtrl = (b.dsclLbCtrl & 0x0000ffffu) | (parts << 24) | (parts << 16);

    const uint64_t lineNum = static_cast<uint64_t>(m.htotal) * basePclk;
    const uint64_t lineDen = static_cast<uint64_t>(baseHtotal) * pclk;
    const uint64_t actNum = static_cast<uint64_t>(m.hactive) * basePclk;
    const uint64_t actDen = static_cast<uint64_t>(baseHactive) * pclk;
    // BLANK_OFFSET_0: the end of the horizontal blank in reference cycles below, the end of the vertical blank
    // in lines above. BLANK_OFFSET_1 (MIN_DST_Y_NEXT_START): preserved on the baseline vertical timing, and
    // computed from Linux DML32 ((VTotal - VFrontPorch + 1) in quarter-lines) for any other vertical timing so
    // it never drops below active height on reduced-blanking high-refresh modes.
    const uint32_t refHBlankEnd = baseHBlankEnd
        ? scaleU32(b.hubpreqBlankOff0 & 0x1fffu, static_cast<uint64_t>(hBlankEnd) * basePclk, static_cast<uint64_t>(baseHBlankEnd) * pclk)
        : (b.hubpreqBlankOff0 & 0x1fffu);
    r.blankOffset0 = (refHBlankEnd & 0x1fffu) | (vBlankEnd << 16);
    const bool sameVert = (m.vactive == b.mode.vactive && m.vtotal == b.mode.vtotal &&
                           m.vfp == b.mode.vfp && m.vsync == b.mode.vsync && m.vbp == b.mode.vbp);
    if (sameVert && b.hubpreqBlankOff1) {
        r.blankOffset1 = b.hubpreqBlankOff1 & 0x3ffffu;
    } else {
        r.blankOffset1 = ((vBlankStart + 1u) * 4u) & 0x3ffffu;
    }
    r.dstDimensions = scaleU32(b.hubpreqDstDim, lineNum, lineDen);
    r.dstAfterScaler = (b.hubpreqDstAfterScaler & ~0x1fffu) |
                       (scaleU32(b.hubpreqDstAfterScaler & 0x1fffu, basePclk, pclk) & 0x1fffu);
    r.vblank1 = scaleU32(b.hubpreqVblank1, lineNum, lineDen);
    r.vblank3 = scaleU32(b.hubpreqVblank3, lineNum, lineDen);
    r.nom1 = scaleU32(b.hubpreqNom1, lineNum, lineDen);
    r.nom5 = scaleU32(b.hubpreqNom5, lineNum, lineDen);
    r.ttuQosWm = (b.hubpreqTtuQosWm & 0x0000ffffu) |
                 ((scaleU32((b.hubpreqTtuQosWm >> 16) & 0x3fffu, lineNum, lineDen) & 0x3fffu) << 16);
    // GLOBAL_TTU_CNTL bits 23:0 hold MIN_TTU_VBLANK in refclk cycles: scale by total vblank duration in two
    // overflow-safe steps (line-time ratio, then vblank-lines ratio), keeping the upper QoS/mode bits.
    const uint32_t minTtuVblank = scaleU32(scaleU32(b.hubpreqGlobalTtuCntl & 0x00ffffffu, lineNum, lineDen),
                                           vBlankLines, baseVBlankLines);
    r.globalTtuCntl = (b.hubpreqGlobalTtuCntl & 0xff000000u) | (minTtuVblank & 0x00ffffffu);
    r.ttuCntl0 = (b.hubpreqTtuCntl0 & 0xff800000u) |
                 (scaleU32(b.hubpreqTtuCntl0 & 0x007fffffu, basePclk, pclk) & 0x007fffffu);
    r.ttuCntl1 = scaleU32(b.hubpreqTtuCntl1, basePclk, pclk);
    r.perLineDel = scaleU32(b.hubpreqPerLineDel, actNum, actDen);
    r.perLineDelPre = scaleU32(b.hubpreqPerLineDelPre, actNum, actDen);
    r.refFreqToPix = scaleU32(b.hubpreqRefToPix, basePclk, pclk);
    return r;
}

// The mailbox of the running DMCUB.
constexpr uint32_t kDmubRegion3Base = 0x60000000u;
constexpr uint32_t kDmubRegion4Base = 0x80000000u;
constexpr uint32_t kDmubRegion5Base = 0xa0000000u;
constexpr uint32_t kDmubAddrMask = 0x1fffffffu;
constexpr uint32_t kDmubWindowEnable = 0x80000000u;

struct DmubRegs {
    uint32_t cntl, scratch0;
    uint32_t inboxBase, inboxSize, inboxWptr, inboxRptr;
    uint32_t region4OffLo, region4OffHi, region4Top;
    uint32_t cw4Base, cw4Top, cw4OffLo, cw4OffHi;
};

enum class DmubAttach : uint32_t {
    Ok = 0,
    Dead = 1,         // a register read all ones
    NotEnabled = 2,   // DMCUB_ENABLE is clear
    NotReady = 3,     // the firmware does not say its mailbox is ready
    BadRing = 4,      // the size or the pointers of inbox1 are not those of a ring of 64-byte commands
    Busy = 5,         // a command is in flight
    NoWindow = 6,     // inbox1 is in no window that is switched on
    OutOfVram = 7,    // the window is not in the VRAM of the card
    NoHistory = 8,    // the slot before the write pointer does not hold a command the GOP sent (probe-side check)
};

// Where inbox1 is in VRAM, from the registers of the DMCUB. inbox1 is addressed in the address space of the
// firmware: region 4 starts at 0x80000000 and has an offset register and a top; the windows of region 3 (CW4
// is the one Linux uses) have a base, a top and an offset each. The offset registers hold the MC address.
inline DmubAttach resolveInbox(const DmubRegs &d, uint64_t vramMcBase, uint64_t vramBytes, uint64_t *vramOffset) {
    if (d.cntl == 0xffffffffu || d.inboxBase == 0xffffffffu || d.inboxSize == 0xffffffffu ||
        d.inboxWptr == 0xffffffffu || d.inboxRptr == 0xffffffffu) return DmubAttach::Dead;
    if (!(d.cntl & bit::kDmubEnable)) return DmubAttach::NotEnabled;
    if (!(d.scratch0 & bit::kDmubMailboxReady)) return DmubAttach::NotReady;
    const uint32_t size = d.inboxSize;
    if (size < 128u || size > 0x10000u || (size & 63u)) return DmubAttach::BadRing;
    if (d.inboxWptr >= size || d.inboxRptr >= size || (d.inboxWptr & 63u) || (d.inboxRptr & 63u)) return DmubAttach::BadRing;
    if (d.inboxWptr != d.inboxRptr) return DmubAttach::Busy;
    uint64_t mc = 0;
    if (d.inboxBase >= kDmubRegion4Base && d.inboxBase < kDmubRegion5Base) {
        if (!(d.region4Top & kDmubWindowEnable)) return DmubAttach::NoWindow;
        const uint32_t rel = d.inboxBase - kDmubRegion4Base;
        if (static_cast<uint64_t>(rel) + size - 1u > (d.region4Top & kDmubAddrMask)) return DmubAttach::NoWindow;
        mc = ((static_cast<uint64_t>(d.region4OffHi) << 32) | d.region4OffLo) + rel;
    } else if (d.inboxBase >= kDmubRegion3Base && d.inboxBase < kDmubRegion4Base) {
        if (!(d.cw4Top & kDmubWindowEnable)) return DmubAttach::NoWindow;
        const uint32_t a = d.inboxBase & kDmubAddrMask, lo = d.cw4Base & kDmubAddrMask, hi = d.cw4Top & kDmubAddrMask;
        if (a < lo || static_cast<uint64_t>(a) + size - 1u > hi) return DmubAttach::NoWindow;
        mc = ((static_cast<uint64_t>(d.cw4OffHi) << 32) | d.cw4OffLo) + (a - lo);
    } else {
        return DmubAttach::NoWindow;
    }
    if (mc < vramMcBase) return DmubAttach::OutOfVram;
    const uint64_t off = mc - vramMcBase;
    if (off >= vramBytes || size > vramBytes - off) return DmubAttach::OutOfVram;
    if (vramOffset) *vramOffset = off;
    return DmubAttach::Ok;
}

// DMUB_CMD__VBIOS / SET_PIXEL_CLOCK: struct set_pixel_clock_parameter_v1_7, 16 bytes, as it was sent and
// consumed on the card (miscinfo 0, CRTC 1, 8 bits per colour).
inline void buildSetPixelClockCmd(uint8_t cmd[64], const ActiveLink &link, uint32_t pclkKhz) {
    memset(cmd, 0, 64);
    cmd[0] = 128u;                    // DMUB_CMD__VBIOS
    cmd[1] = 2u;                      // DMUB_CMD__VBIOS_SET_PIXEL_CLOCK
    cmd[3] = 16u;                     // payload bytes
    const uint32_t pixclk100Hz = pclkKhz * 10u;
    memcpy(cmd + 4, &pixclk100Hz, 4);
    cmd[4 + 4] = link.pllId;
    cmd[4 + 5] = link.encoderObjId;
    cmd[4 + 6] = link.digMode;        // ATOM_ENCODER_MODE_HDMI 3, DVI 2
}

constexpr uint8_t kTransmitterDisable = 0u;   // ATOM_TRANSMITTER_ACTION_DISABLE
constexpr uint8_t kTransmitterEnable = 1u;    // ATOM_TRANSMITTER_ACTION_ENABLE

// DMUB_CMD__VBIOS / DIG1_TRANSMITTER_CONTROL: struct dmub_dig_transmitter_control_data_v1_7, 60 bytes, filled
// as Linux fills it and as it was consumed on the card. DISABLE names the connector and carries no lanes and
// no clock; ENABLE carries four lanes and the symbol clock (the pixel clock for TMDS at 8 bits) and leaves the
// connector zero. HPO_instance is (uint8_t)(0 - ENGINE_ID_HPO_0) for an output that is not HPO.
inline void buildTransmitterCmd(uint8_t cmd[64], const ActiveLink &link, uint8_t action, uint32_t pclkKhz) {
    memset(cmd, 0, 64);
    cmd[0] = 128u;                    // DMUB_CMD__VBIOS
    cmd[1] = 1u;                      // DMUB_CMD__VBIOS_DIG1_TRANSMITTER_CONTROL
    cmd[3] = 60u;                     // payload bytes
    const bool enable = action == kTransmitterEnable;
    const uint32_t symclk10k = enable ? pclkKhz / 10u : 0u;
    cmd[4 + 0] = link.phyId;
    cmd[4 + 1] = action;
    cmd[4 + 2] = link.digMode;
    cmd[4 + 3] = enable ? 4u : 0u;
    memcpy(cmd + 4 + 4, &symclk10k, 4);
    cmd[4 + 8] = static_cast<uint8_t>(link.hpdSel + 1u);   // 1 is HPD1
    cmd[4 + 9] = link.feMask;
    cmd[4 + 10] = enable ? 0u : link.connectorObjId;
    cmd[4 + 11] = 0xf6u;
}

// One transaction of the I2C engine (DC_I2C_TRANSACTIONn): start, stop on a NACK, `count` data bytes, a stop
// after the last transaction.
inline uint32_t i2cTransaction(bool read, bool stop, uint32_t count) {
    return (read ? 1u : 0u) | (1u << 8) | (1u << 12) | (stop ? (1u << 13) : 0u) | ((count & 0x3ffu) << 16);
}

// The I2C line of the connector, from what the GOP left: the line it selected last when that line has a
// prescale, else the only line that has one. 0xff when that does not name a line.
inline uint8_t pickDdcLine(uint32_t control, const uint32_t speed[5]) {
    const uint32_t sel = (control >> 8) & 7u;
    if (control != 0xffffffffu && sel < 5u && speed[sel] != 0xffffffffu && (speed[sel] >> 16)) return static_cast<uint8_t>(sel);
    uint8_t found = 0xff;
    for (uint8_t i = 0; i < 5; i++) {
        if (speed[i] == 0xffffffffu || !(speed[i] >> 16)) continue;
        if (found != 0xff) return 0xff;
        found = i;
    }
    return found;
}

// Why the mode change of this card is or is not available.
enum class Reason : uint32_t {
    Ok = 0,
    NotAsked = 1,        // boot-arg rednavi_navi33_modeset=1 is missing
    NoLink = 2,          // no lit output was found
    DisplayPort = 3,     // the output is DisplayPort
    TimingDisagrees = 4, // the timing of the pipe could not be decoded or the picture is scaled
    NoDmub = 5,          // the mailbox of the DMCUB was not found
    Guard = 6,           // the last attempt never finished: nvram rednavi-modeset-guard says armed
    NoDdc = 7,           // no I2C line could be told from the registers
    NoEdid = 8,          // the EDID could not be read or is not valid
};

} // namespace modeset
} // namespace rn_navi33

#endif
