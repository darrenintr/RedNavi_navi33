// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#include "rn_vk_video.h"
#include "rn_video_layout.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static void test_h264_avcc_parse(void) {
    // avcC: version=1, profile=100 (High), compat=0, level=41, lengthSizeMinusOne=3 (len=4),
    // numSPS=1 (0xe1), spsLen=4, SPS={0x67,0x64,0x00,0x29}, numPPS=1, ppsLen=3, PPS={0x68,0xeb,0xe3}
    const uint8_t avcc[] = {
        0x01, 0x64, 0x00, 0x29, 0xff, 0xe1,
        0x00, 0x04, 0x67, 0x64, 0x00, 0x29,
        0x01,
        0x00, 0x03, 0x68, 0xeb, 0xe3,
    };
    uint8_t out[64];
    rn_vk_video_extradata_info_t info;
    int rc = rn_vk_video_parse_extradata(RN_VDEC_H264, avcc, sizeof(avcc), out, sizeof(out), &info);
    assert(rc == 0);
    assert(info.nal_length_size == 4);
    assert(info.profile_idc == 0x64);
    assert(info.level_idc == 0x29);
    assert(info.sps_count == 1);
    assert(info.pps_count == 1);
    assert(info.annexb_header_bytes == (4 + 4 + 4 + 3));

    const uint8_t expected[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x29,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xeb, 0xe3,
    };
    assert(memcmp(out, expected, sizeof(expected)) == 0);

    // Small buffer returns -ENOSPC
    rc = rn_vk_video_parse_extradata(RN_VDEC_H264, avcc, sizeof(avcc), out, 8, &info);
    assert(rc == -ENOSPC);

    // Truncated avcC returns -EINVAL
    rc = rn_vk_video_parse_extradata(RN_VDEC_H264, avcc, 6, out, sizeof(out), &info);
    assert(rc == -EINVAL);
    rc = rn_vk_video_parse_extradata(RN_VDEC_H264, avcc, sizeof(avcc) - 1, out, sizeof(out), &info);
    assert(rc == -EINVAL);
}

static void test_hevc_hvcc_parse(void) {
    // Minimal hvcC: 23-byte header + 3 arrays (VPS=32, SPS=33, PPS=34)
    const uint8_t hvcc[] = {
        0x01,                   // configurationVersion
        0x01,                   // profile_space=0, tier=0, profile_idc=1 (Main)
        0x60, 0x00, 0x00, 0x00, // profile_compatibility_flags
        0x90, 0x00, 0x00, 0x00, 0x00, 0x00, // constraint_indicator_flags
        0x5d,                   // general_level_idc = 93 (3.1)
        0xf0, 0x00,             // min_spatial_segmentation_idc
        0xfc,                   // parallelismType
        0xfd,                   // chromaFormat
        0xf8,                   // bitDepthLumaMinus8
        0xf8,                   // bitDepthChromaMinus8
        0x00, 0x00,             // avgFrameRate
        0x0f,                   // lengthSizeMinusOne = 3 -> 4 bytes
        0x03,                   // numOfArrays = 3
        // Array 0: VPS (32), 1 NALU of len 3
        0xa0, 0x00, 0x01, 0x00, 0x03, 0x40, 0x01, 0x0c,
        // Array 1: SPS (33), 1 NALU of len 3
        0xa1, 0x00, 0x01, 0x00, 0x03, 0x42, 0x01, 0x01,
        // Array 2: PPS (34), 1 NALU of len 2
        0xa2, 0x00, 0x01, 0x00, 0x02, 0x44, 0x01,
    };
    uint8_t out[64];
    rn_vk_video_extradata_info_t info;
    int rc = rn_vk_video_parse_extradata(RN_VDEC_HEVC, hvcc, sizeof(hvcc), out, sizeof(out), &info);
    assert(rc == 0);
    assert(info.nal_length_size == 4);
    assert(info.profile_idc == 1);
    assert(info.level_idc == 93);
    assert(info.vps_count == 1);
    assert(info.sps_count == 1);
    assert(info.pps_count == 1);
    assert(info.annexb_header_bytes == (4 + 3 + 4 + 3 + 4 + 2));

    rc = rn_vk_video_parse_extradata(RN_VDEC_HEVC, hvcc, 22, out, sizeof(out), &info);
    assert(rc == -EINVAL);
}

static void test_av1_av1c_parse(void) {
    // av1C: marker=1, version=1 -> 0x81; profile=0 (Main), level=8 -> 0x08; tier/bitdepth -> 0x0c; 0x00
    const uint8_t av1c[] = {0x81, 0x08, 0x0c, 0x00};
    rn_vk_video_extradata_info_t info;
    int rc = rn_vk_video_parse_extradata(RN_VDEC_AV1, av1c, sizeof(av1c), NULL, 0, &info);
    assert(rc == 0);
    assert(info.nal_length_size == 0);
    assert(info.profile_idc == 0);
    assert(info.level_idc == 8);
    assert(info.annexb_header_bytes == 0);

    const uint8_t bad_av1c[] = {0x01, 0x08, 0x0c, 0x00};
    assert(rn_vk_video_parse_extradata(RN_VDEC_AV1, bad_av1c, sizeof(bad_av1c), NULL, 0, &info) == -EINVAL);
}

static void test_length_prefixed_to_annexb(void) {
    // 4-byte length-prefixed two NALUs
    const uint8_t src4[] = {
        0x00, 0x00, 0x00, 0x03, 0x65, 0x88, 0x84,
        0x00, 0x00, 0x00, 0x02, 0x41, 0x9a,
    };
    uint8_t dst[64];
    uint32_t offsets[4] = {0};
    uint32_t scount = 0;

    int n = rn_vk_video_length_prefixed_to_annexb(src4, sizeof(src4), 4, dst, sizeof(dst),
                                                  offsets, 4, &scount);
    assert(n == (4 + 3 + 4 + 2));
    assert(scount == 2);
    assert(offsets[0] == 0);
    assert(offsets[1] == 7);
    const uint8_t exp4[] = {
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84,
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9a,
    };
    assert(memcmp(dst, exp4, sizeof(exp4)) == 0);

    // 2-byte length prefix
    const uint8_t src2[] = {0x00, 0x02, 0x01, 0x02};
    n = rn_vk_video_length_prefixed_to_annexb(src2, sizeof(src2), 2, dst, sizeof(dst), NULL, 0, &scount);
    assert(n == 6 && scount == 1);

    // 1-byte length prefix
    const uint8_t src1[] = {0x02, 0xaa, 0xbb};
    n = rn_vk_video_length_prefixed_to_annexb(src1, sizeof(src1), 1, dst, sizeof(dst), NULL, 0, &scount);
    assert(n == 6 && scount == 1);

    // Buffer too small
    n = rn_vk_video_length_prefixed_to_annexb(src4, sizeof(src4), 4, dst, 6, NULL, 0, &scount);
    assert(n == -ENOSPC);

    // Truncated NALU length
    n = rn_vk_video_length_prefixed_to_annexb(src4, sizeof(src4) - 1, 4, dst, sizeof(dst), NULL, 0, &scount);
    assert(n == -EINVAL);

    // Pass-through Annex-B (nal_length_size == 0)
    n = rn_vk_video_length_prefixed_to_annexb(exp4, sizeof(exp4), 0, dst, sizeof(dst), offsets, 4, &scount);
    assert(n == (int)sizeof(exp4) && scount == 1 && offsets[0] == 0);
    assert(memcmp(dst, exp4, sizeof(exp4)) == 0);
}

static void test_import_span(void) {
    const uintptr_t base = 0x10000;
    const uintptr_t y = base + 32, uv = base + 32 + 4 * 128;
    uintptr_t start = 0;
    size_t span = 0;
    assert(rn_video_import_span(base, 4096, y, 128, uv, 128, 5, 4, 10, 4096, 64, &start, &span) == 1);
    assert(start == base && span == 4096);
    assert(rn_video_import_span(base, 4095, y, 128, uv, 128, 5, 4, 10, 4096, 64, &start, &span) == 0);
    assert(rn_video_import_span(base, 32 + 4 * 128 + 255, y, 128, uv, 128, 5, 4, 10, 4096, 64,
                                &start, &span) == 0);
    assert(rn_video_import_span(base, 32 + 4 * 128 + 128 + 12 - 1, y, 128, uv, 128, 5, 4, 10, 4096, 64,
                                &start, &span) == -EINVAL);
    assert(rn_video_import_span(base, 4096, y, 128, y + 128, 128, 5, 4, 10, 4096, 64,
                                &start, &span) == -EINVAL);
    assert(rn_video_import_span(UINTPTR_MAX - 4095, 4096, UINTPTR_MAX - 63, 128, UINTPTR_MAX - 31, 128,
                                5, 4, 10, 4096, 64, &start, &span) == -EINVAL);
    assert(rn_video_import_span(base, 4096, y, 16, uv, 8, 5, 4, 10, 4096, 64, &start, &span) == -EINVAL);
    assert(rn_video_import_span(base, 4096, y, 128, base + 8, 128, 5, 4, 10, 4096, 64,
                                &start, &span) == -EINVAL);
    assert(rn_video_import_span(base, 4096, uv, 128, base + 32, 128, 5, 2, 10, 4096, 64,
                                &start, &span) == 0);
    assert(rn_video_import_span(0, 0, y, 128, uv, 128, 5, 4, 10, 4096, 64, &start, &span) == 0);
}

int main(void) {
    test_import_span();
    test_h264_avcc_parse();
    test_hevc_hvcc_parse();
    test_av1_av1c_parse();
    test_length_prefixed_to_annexb();
    printf("rn_vk_video_test: all bitstream tests passed\n");
    return 0;
}
