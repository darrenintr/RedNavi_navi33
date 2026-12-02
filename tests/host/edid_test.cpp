// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Host tests for RedNavi/edid.cpp. Run with `make test`.
#include "../../RedNavi/edid.h"
#include <stdio.h>
#include <string.h>

// The base block and CTA extension of a Samsung F24G3xTF as the probe read it over AUX, with the serial number
// removed and the checksum recomputed.
static const uint8_t kEdid[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x4c, 0x2d, 0x0b, 0x71, 0x00, 0x00, 0x00, 0x00,
    0x06, 0x1f, 0x01, 0x04, 0xb5, 0x35, 0x1d, 0x78, 0x3b, 0xb6, 0xe0, 0xa3, 0x56, 0x50, 0xa0, 0x27,
    0x0e, 0x50, 0x54, 0xbf, 0xef, 0x00, 0x81, 0x80, 0x81, 0xbc, 0x95, 0x00, 0x95, 0x3c, 0xb3, 0x00,
    0xb3, 0x3c, 0xd1, 0xc0, 0xd1, 0xfc, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
    0x45, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xff, 0x00, 0x30, 0x0a, 0x20,
    0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30,
    0x90, 0xb4, 0xb4, 0x22, 0x01, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc,
    0x00, 0x46, 0x32, 0x34, 0x47, 0x33, 0x78, 0x54, 0x46, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x01, 0xf0,
    0x02, 0x03, 0x26, 0xf1, 0x4b, 0x01, 0x03, 0x05, 0x14, 0x04, 0x13, 0x1f, 0x12, 0x02, 0x11, 0x90,
    0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0x6d, 0x1a, 0x00, 0x00, 0x02, 0x01, 0x30, 0x90,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x86, 0x6f, 0x80, 0xa0, 0x70, 0x38, 0x40, 0x40, 0x30, 0x20,
    0x35, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0xfb, 0x7e, 0x80, 0x72, 0x70, 0x38, 0x1e, 0x40,
    0x18, 0x20, 0x35, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd,
};

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static const rn_mode *find(const rn_edid_info &i, unsigned w, unsigned h, unsigned r) {
    for (unsigned k = 0; k < i.mode_count; k++)
        if (i.modes[k].hactive == w && i.modes[k].vactive == h && i.modes[k].refresh_hz == r) return &i.modes[k];
    return nullptr;
}

static void testParse() {
    rn_edid_info info;
    CHECK(rn_edid_parse(kEdid, sizeof(kEdid), &info) == 0);
    CHECK(!strcmp(info.name, "F24G3xTF"));
    CHECK(info.mode_count > 5);
    CHECK(info.modes[0].preferred == 1 && info.modes[0].hactive == 1920 && info.modes[0].vactive == 1080);
    CHECK(info.modes[0].pclk_khz == 148500 && info.modes[0].htotal == 2200 && info.modes[0].vtotal == 1125);
    CHECK(info.modes[0].hfp == 88 && info.modes[0].hsync == 44 && info.modes[0].hbp == 148);
    CHECK(info.modes[0].vfp == 4 && info.modes[0].vsync == 5 && info.modes[0].vbp == 36);
    CHECK(info.modes[0].hsync_pos == 1 && info.modes[0].vsync_pos == 1 && info.modes[0].refresh_hz == 60);
    const rn_mode *m720 = find(info, 1280, 720, 60);
    CHECK(m720 && m720->pclk_khz == 74250 && m720->htotal == 1650 && m720->vtotal == 750 && m720->vic == 4);
    const rn_mode *m1080p50 = find(info, 1920, 1080, 50);
    CHECK(m1080p50 && m1080p50->pclk_khz == 148500 && m1080p50->htotal == 2640);
    CHECK(find(info, 640, 480, 60));
    for (unsigned a = 0; a < info.mode_count; a++)                       // no duplicates
        for (unsigned b = a + 1; b < info.mode_count; b++)
            CHECK(!(info.modes[a].hactive == info.modes[b].hactive && info.modes[a].vactive == info.modes[b].vactive &&
                    info.modes[a].refresh_hz == info.modes[b].refresh_hz));
    for (unsigned k = 0; k < info.mode_count; k++) {                      // totals add up
        const rn_mode &m = info.modes[k];
        CHECK(m.htotal == m.hactive + m.hfp + m.hsync + m.hbp);
        CHECK(m.vtotal == m.vactive + m.vfp + m.vsync + m.vbp);
    }
}

static void testBad() {
    rn_edid_info info;
    uint8_t bad[256];
    memcpy(bad, kEdid, 256);
    bad[20] ^= 1;                                                        // breaks the first checksum
    CHECK(rn_edid_parse(bad, 256, &info) < 0);
    memcpy(bad, kEdid, 256);
    bad[255] ^= 1;                                                       // breaks the extension only
    CHECK(rn_edid_parse(bad, 256, &info) == 0 && info.mode_count >= 1 && !find(info, 1280, 720, 60) == !find(info, 1280, 720, 60));
    CHECK(rn_edid_parse(kEdid, 64, &info) < 0);
    memcpy(bad, kEdid, 256);
    bad[0] = 1;
    CHECK(rn_edid_parse(bad, 256, &info) < 0);
}

static void testCvt() {
    rn_mode m;
    CHECK(rn_cvt_rb(1920, 1080, 60, &m) == 0 && m.pclk_khz == 138500 && m.htotal == 2080 && m.vtotal == 1111);
    CHECK(m.hsync == 32 && m.hfp == 48 && m.hbp == 80 && m.vfp == 3 && m.vsync == 5 && m.hsync_pos == 1 && m.vsync_pos == 0);
    CHECK(rn_cvt_rb(1280, 720, 60, &m) == 0 && m.pclk_khz == 64000 && m.vtotal == 741);
    CHECK(rn_cvt_rb(1024, 768, 60, &m) == 0 && m.pclk_khz == 56000 && m.vtotal == 790 && m.vsync == 4);
    CHECK(rn_cvt_rb(0, 768, 60, &m) < 0);
}

static void testLinkRate() {
    rn_mode m;
    CHECK(rn_cvt_rb(1920, 1080, 60, &m) == 0 && rn_min_dp_link_rate(&m, 4) == 0x06);
    rn_edid_info info;
    rn_edid_parse(kEdid, sizeof(kEdid), &info);
    CHECK(rn_min_dp_link_rate(&info.modes[0], 4) == 0x06);
    CHECK(rn_min_dp_link_rate(&info.modes[0], 1) == 0x1E);                // 445 MB/s with headroom needs HBR3 on one lane
    m = info.modes[0];
    m.pclk_khz = 594000;                                                  // 4K60
    CHECK(rn_min_dp_link_rate(&m, 4) == 0x1E);                            // 1782 MB/s is above 80% of HBR2 x4 (1728)
    m.pclk_khz = 325070;
    CHECK(rn_min_dp_link_rate(&m, 4) == 0x14);                            // 1080p144: HBR2 like Linux
    m.pclk_khz = 5000000;
    CHECK(rn_min_dp_link_rate(&m, 4) < 0);
}

// A copy of kEdid whose CTA data-block area (extension bytes 4..37, the dtdOffset of this EDID is 38)
// is replaced by `blocks`, the rest padded with empty blocks, and the extension checksum recomputed.
static void edidWithBlocks(uint8_t *out, const uint8_t *blocks, unsigned n) {
    memcpy(out, kEdid, 256);
    memset(out + 132, 0, 166 - 132);
    memcpy(out + 132, blocks, n);
    uint8_t sum = 0;
    for (unsigned i = 128; i < 255; i++) sum = static_cast<uint8_t>(sum + out[i]);
    out[255] = static_cast<uint8_t>(0 - sum);
}

static void testVendorBlocks() {
    rn_edid_info info;
    uint8_t ed[256];
    // HDMI vendor specific data block (OUI 0x000C03): byte 6 is the maximum TMDS clock in 5 MHz units.
    const uint8_t hdmi[] = {0x67, 0x03, 0x0C, 0x00, 0x11, 0x22, 0x33, 0x78};
    edidWithBlocks(ed, hdmi, sizeof(hdmi));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    CHECK(info.hdmi == 1 && info.max_tmds_mhz == 600);
    // HDMI Forum vendor specific data block (OUI 0xC45DD8): byte 4 is the maximum TMDS clock in 5 MHz units,
    // byte 5 holds SCDC_Present/RR_Capable/LTE_340Mcsc_scramble, byte 6 high nibble holds Max_FRL_Rate.
    const uint8_t hf[] = {0x65, 0xD8, 0x5D, 0xC4, 0x01, 0x14};
    edidWithBlocks(ed, hf, sizeof(hf));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    CHECK(info.hdmi == 0 && info.hf_vsdb == 1 && info.max_tmds_mhz == 100 && info.scdc_present == 0 && info.max_frl_rate == 0);
    const uint8_t hf21[] = {0x67, 0xD8, 0x5D, 0xC4, 0x01, 0x78, 0xC8, 0x50};
    edidWithBlocks(ed, hf21, sizeof(hf21));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    CHECK(info.hf_vsdb == 1 && info.max_tmds_mhz == 600 && info.scdc_present == 1 &&
          info.rr_capable == 1 && info.lte_340mcsc_scramble == 1 && info.max_frl_rate == 5);
    // Out-of-range FRL rate (> 6) is ignored.
    const uint8_t hfBadFrl[] = {0x67, 0xD8, 0x5D, 0xC4, 0x01, 0x78, 0x80, 0xF0};
    edidWithBlocks(ed, hfBadFrl, sizeof(hfBadFrl));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    CHECK(info.hf_vsdb == 1 && info.scdc_present == 1 && info.max_frl_rate == 0);
    // When both name a clock the larger wins.
    const uint8_t both[] = {0x67, 0x03, 0x0C, 0x00, 0x11, 0x22, 0x33, 0x18,
                            0x65, 0xD8, 0x5D, 0xC4, 0x01, 0x28};
    edidWithBlocks(ed, both, sizeof(both));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    CHECK(info.hdmi == 1 && info.hf_vsdb == 1 && info.max_tmds_mhz == 200);
    // The monitor's own EDID carries no HDMI block.
    CHECK(rn_edid_parse(kEdid, sizeof(kEdid), &info) == 0 && info.hdmi == 0 && info.hf_vsdb == 0 && info.max_tmds_mhz == 0);
}

static void testHdmiForumSinkCapabilities() {
    rn_edid_info info;
    uint8_t ed[256];
    // Extended tag 0x79, two reserved bytes, then the HDMI Forum payload.
    const uint8_t blocks[] = {0xe7, 0x79, 0, 0, 1, 120, 0xc8, 0x60};
    edidWithBlocks(ed, blocks, sizeof(blocks));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    CHECK(!info.hdmi && !info.hf_vsdb && info.hf_scdb && info.max_tmds_mhz == 600);
    CHECK(info.scdc_present && info.rr_capable && info.lte_340mcsc_scramble && info.max_frl_rate == 6);

    const uint8_t shortBlock[] = {0xe6, 0x79, 0, 0, 1, 120, 0xc8};
    edidWithBlocks(ed, shortBlock, sizeof(shortBlock));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    CHECK(!info.hf_scdb && !info.scdc_present && !info.max_frl_rate && !info.max_tmds_mhz);
}

static void testCtaVideoModes() {
    rn_edid_info info;
    uint8_t ed[256];
    // Native 720p60, ultrawide, 64:27 UHD, and DCI 4K including extended SVDs.
    const uint8_t blocks[] = {0x48, 0x84, 86, 89, 113, 120, 102, 218, 219};
    edidWithBlocks(ed, blocks, sizeof(blocks));
    CHECK(rn_edid_parse(ed, sizeof(ed), &info) == 0);
    const rn_mode *native = find(info, 1280, 720, 60);
    CHECK(native && native->vic == 4);
    const rn_mode *wide = find(info, 2560, 1080, 24);
    CHECK(wide && wide->vic == 86 && wide->htotal == 3750 && wide->vtotal == 1100);
    CHECK(find(info, 2560, 1080, 48) && find(info, 2560, 1080, 50));
    const rn_mode *uhd = find(info, 3840, 2160, 120);
    CHECK(uhd && uhd->vic == 120 && uhd->pclk_khz == 1188000);
    const rn_mode *dci = find(info, 4096, 2160, 60);
    CHECK(dci && dci->vic == 102 && dci->pclk_khz == 594000 && dci->htotal == 4400);
    const rn_mode *dci100 = find(info, 4096, 2160, 100);
    CHECK(dci100 && dci100->vic == 218 && dci100->htotal == 5280);
    const rn_mode *dci120 = find(info, 4096, 2160, 120);
    CHECK(dci120 && dci120->vic == 219 && dci120->htotal == 4400);
    CHECK(!find(info, 2560, 1080, 60) && !find(info, 2560, 1080, 100));
}

int main() {
    testParse();
    testBad();
    testCvt();
    testLinkRate();
    testVendorBlocks();
    testHdmiForumSinkCapabilities();
    testCtaVideoModes();
    printf(failures ? "%d FAILED\n" : "all edid tests passed\n", failures);
    return failures ? 1 : 0;
}
