// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Navi 33 DCN 3.2.1 Variable Refresh Rate (Adaptive-Sync / HDMI VRR) EDID
// parser and OTG DRR register encoder (matches Linux v6.12 optc32_set_drr and
// dcn_3_2_1_offset.h / dcn_3_2_1_sh_mask.h, DMU segment 2).
#ifndef REDNAVI_NAVI33_DCN_VRR_H
#define REDNAVI_NAVI33_DCN_VRR_H

#include <stddef.h>
#include <stdint.h>
#include "edid.h"

namespace rn_navi33 {
namespace dcn_vrr {

constexpr uint32_t kMaxPipes = 4u;

// DMU segment 2 dword offsets (stride 0x80 per OTG pipe 0..3).
constexpr uint32_t kOtgVTotalMin[kMaxPipes] = {0x1b30u, 0x1bb0u, 0x1c30u, 0x1cb0u};
constexpr uint32_t kOtgVTotalMax[kMaxPipes] = {0x1b31u, 0x1bb1u, 0x1c31u, 0x1cb1u};
constexpr uint32_t kOtgVTotalControl[kMaxPipes] = {0x1b33u, 0x1bb3u, 0x1c33u, 0x1cb3u};

// OTG_V_TOTAL_CONTROL bits (dcn_3_2_1_sh_mask.h).
constexpr uint32_t kVTotalMinSel = 1u << 0;
constexpr uint32_t kVTotalMaxSel = 1u << 1;
constexpr uint32_t kForceLockOnEvent = 1u << 4;
constexpr uint32_t kSetVTotalMinMaskTrigA = (1u << 1) << 16; // TRIGA manual/flip trigger

struct RangeCaps {
    bool supported {false};
    uint16_t minHz {0};
    uint16_t maxHz {0};
    bool fromHdmiHfVsdb {false};
    bool fromMonitorRangeDesc {false};
};

// Parse EDID base block Monitor Range Limits descriptor (tag 0xFD) and CTA-861
// HDMI Forum VSDB (OUI 0xC45DD8) VRRmin/VRRmax fields.
inline RangeCaps parseEdidVrrCaps(const uint8_t *edid, size_t len) {
    RangeCaps caps {};
    if (!edid || len < 128u) return caps;

    // 1. Base block 18-byte descriptors at offsets 54, 72, 90, 108.
    for (size_t off = 54u; off + 18u <= 126u; off += 18u) {
        if (edid[off] == 0u && edid[off + 1u] == 0u && edid[off + 2u] == 0u &&
            edid[off + 3u] == 0xfdu) {
            const uint8_t flags = edid[off + 4u];
            const uint16_t minV = static_cast<uint16_t>(edid[off + 5u]) + ((flags & 0x01u) ? 255u : 0u);
            const uint16_t maxV = static_cast<uint16_t>(edid[off + 6u]) + ((flags & 0x02u) ? 255u : 0u);
            if (minV >= 24u && maxV > minV && maxV <= 500u) {
                caps.minHz = minV;
                caps.maxHz = maxV;
                caps.fromMonitorRangeDesc = true;
                caps.supported = true;
            }
        }
    }

    // 2. CTA-861 extension blocks: look for HF-VSDB (OUI 0xC45DD8) VRR fields.
    for (size_t blk = 128u; blk + 128u <= len; blk += 128u) {
        if (edid[blk] != 0x02u) continue; // CTA-861 tag
        const uint8_t dtdOff = edid[blk + 2u];
        if (dtdOff < 4u || dtdOff > 127u) continue;
        size_t pos = blk + 4u;
        const size_t end = blk + dtdOff;
        while (pos < end) {
            const uint8_t hdr = edid[pos];
            const uint8_t tag = static_cast<uint8_t>((hdr >> 5) & 0x7u);
            const uint8_t blen = static_cast<uint8_t>(hdr & 0x1fu);
            if (pos + 1u + blen > end) break;
            if (tag == 3u && blen >= 10u &&
                edid[pos + 1u] == 0xd8u && edid[pos + 2u] == 0x5du && edid[pos + 3u] == 0xc4u) {
                // HDMI 2.1 HF-VSDB: byte 9 bits 5:0 = VRRmin, byte 9 bits 7:6 = VRRmax[9:8], byte 10 = VRRmax[7:0].
                const uint8_t b9 = edid[pos + 9u];
                const uint8_t b10 = edid[pos + 10u];
                const uint16_t vrrMin = static_cast<uint16_t>(b9 & 0x3fu);
                const uint16_t vrrMax = static_cast<uint16_t>(((b9 & 0xc0u) << 2) | b10);
                if (vrrMin >= 20u && (vrrMax == 0u || vrrMax > vrrMin)) {
                    caps.minHz = vrrMin;
                    if (vrrMax > vrrMin && vrrMax <= 500u) caps.maxHz = vrrMax;
                    caps.fromHdmiHfVsdb = true;
                    caps.supported = (caps.maxHz > caps.minHz);
                }
            }
            pos += 1u + blen;
        }
    }
    return caps;
}

struct DrrRegs {
    bool enabled {false};
    uint32_t vTotalMinReg {0};     // OTG_V_TOTAL_MIN (actual - 1)
    uint32_t vTotalMaxReg {0};     // OTG_V_TOTAL_MAX (actual - 1)
    uint32_t vTotalControlReg {0}; // OTG_V_TOTAL_CONTROL
};

// Compute OTG DRR registers for `mode` clamped to `caps` (or fixed refresh when `enable == false`).
inline DrrRegs computeDrrRegs(const rn_mode &mode, const RangeCaps &caps, bool enable) {
    DrrRegs r {};
    if (!mode.htotal || !mode.vtotal || !mode.pclk_khz) return r;
    const uint32_t nominalVTotal = mode.vtotal;
    if (!enable || !caps.supported || caps.minHz == 0u || caps.maxHz <= caps.minHz) {
        r.enabled = false;
        r.vTotalMinReg = nominalVTotal - 1u;
        r.vTotalMaxReg = nominalVTotal - 1u;
        r.vTotalControlReg = 0u;
        return r;
    }

    // Clamp maxHz to the current mode's nominal refresh rate so vTotalMin >= nominalVTotal.
    const uint32_t pclkHz = static_cast<uint32_t>(mode.pclk_khz) * 1000u;
    uint32_t vMin = nominalVTotal;
    uint32_t vMax = static_cast<uint32_t>((static_cast<uint64_t>(pclkHz) +
                    (static_cast<uint64_t>(mode.htotal) * caps.minHz) / 2ull) /
                    (static_cast<uint64_t>(mode.htotal) * caps.minHz));
    if (vMax < vMin) vMax = vMin;
    if (vMax > 0x7fffu) vMax = 0x7fffu;

    r.enabled = (vMax > vMin);
    r.vTotalMinReg = vMin - 1u;
    r.vTotalMaxReg = vMax - 1u;
    r.vTotalControlReg = r.enabled
        ? (kVTotalMinSel | kVTotalMaxSel | kSetVTotalMinMaskTrigA)
        : 0u;
    return r;
}

} // namespace dcn_vrr
} // namespace rn_navi33

#endif
