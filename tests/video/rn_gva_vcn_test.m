// SPDX-License-Identifier: BSD-3-Clause
// Offscreen input and output check. No AppleGVA registration or screen access.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <errno.h>
#include "rn_gva_vcn.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); exit(1); } } while (0)
enum { width = 1920, height = 1080, frames = 4 };

static CVPixelBufferRef makeBuffer(OSType format) {
    CVPixelBufferRef b = NULL;
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    CHECK(!CVPixelBufferCreate(NULL, width, height, format, (__bridge CFDictionaryRef)attrs, &b));
    CHECK(CVPixelBufferGetIOSurface(b));
    return b;
}

static void decoded(void *context, void *source, OSStatus rc, VTDecodeInfoFlags flags, CVImageBufferRef img,
                    CMTime pts, CMTime duration) {
    (void)duration;
    unsigned frame = (unsigned)(uintptr_t)source;
    CHECK(!rc && img && !(flags & kVTDecodeInfo_FrameDropped) && frame < frames);
    CHECK(!CMTimeCompare(pts, CMTimeMake(frame, 60)));
    CHECK(CVPixelBufferGetWidth(img) == width && CVPixelBufferGetHeight(img) == height);
    CHECK(!CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly));
    CHECK(CVPixelBufferGetPlaneCount(img) == 2);
    uint8_t *row = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0) +
                   512 * CVPixelBufferGetBytesPerRowOfPlane(img, 0);
    for (unsigned j = 0; j < frames; ++j) CHECK(abs(row[128 + 384*j] - (frame == j ? 200 : 48)) < 12);
    CHECK(!CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly));
    unsigned old = __atomic_fetch_or((unsigned *)context, 1u << frame, __ATOMIC_RELAXED);
    CHECK(!(old & (1u << frame)));
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 2);
        rn_gva_vcn *stream = NULL;
        CHECK(rn_gva_vcn_open(&stream, argv[1], width - 1, height, 60, 1, 26) == -EINVAL && !stream);
        int rc = rn_gva_vcn_open(&stream, argv[1], width, height, 60, 1, 26);
        if (rc) fprintf(stderr, "VCN open returned %d\n", rc);
        CHECK(!rc && stream);
        CVPixelBufferRef src = makeBuffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
        CVPixelBufferRef wrong = makeBuffer(kCVPixelFormatType_32BGRA);
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(src);
        const size_t cap = 8u << 20;
        rn_vk_venc_frame_out_t pkt = {.bitstream = malloc(cap), .bitstream_cap = cap};
        uint8_t *avcc = malloc(cap);
        CHECK(pkt.bitstream && avcc);
        CHECK(rn_gva_vcn_encode(stream, CVPixelBufferGetIOSurface(wrong), 0, true, &pkt) == -ENOTSUP);
        CHECK(rn_gva_vcn_encode(stream, surface, 0, false, &pkt) == -EINVAL && !pkt.bitstream_size);
        CVPixelBufferRelease(wrong);
        unsigned seen = 0;
        CMVideoFormatDescriptionRef fmt = NULL;
        VTDecompressionSessionRef decoder = NULL;
        for (unsigned i = 0; i < frames; ++i) {
            CHECK(!CVPixelBufferLockBaseAddress(src, 0));
            size_t stride = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
            uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(src, 0);
            for (int r = 0; r < height; ++r) {
                memset(y + stride*r, 48, width);
                memset(y + stride*r + 384*i, 200, 256);
            }
            memset(CVPixelBufferGetBaseAddressOfPlane(src, 1), 128, CVPixelBufferGetBytesPerRowOfPlane(src, 1) * height/2);
            CHECK(!CVPixelBufferUnlockBaseAddress(src, 0));
            bool idr = i == 0 || i == 2;
            rc = rn_gva_vcn_encode(stream, surface, i, idr, &pkt);
            if (rc) fprintf(stderr, "VCN submit returned %d\n", rc);
            CHECK(!rc && pkt.bitstream_size && pkt.is_keyframe == idr && pkt.pts == i);
            if (idr) {
                const uint8_t *sets[4];
                size_t lengths[4];
                int n = rn_vk_venc_extract_param_sets(RN_VENC_H264, pkt.bitstream, pkt.bitstream_size, sets, lengths, 4);
                CHECK(n == 2);
                CMVideoFormatDescriptionRef cfg = NULL;
                CHECK(!CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, sets, lengths, 4, &cfg));
                if (!fmt) {
                    fmt = cfg;
                    VTDecompressionOutputCallbackRecord callback = {decoded, &seen};
                    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:
                                             @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
                    CHECK(!VTDecompressionSessionCreate(NULL, fmt, NULL, (__bridge CFDictionaryRef)attrs,
                                                        &callback, &decoder));
                } else {
                    CHECK(CMFormatDescriptionEqual(fmt, cfg));
                    CFRelease(cfg);
                }
            }
            int n = rn_vk_venc_annexb_to_length_prefixed_vcl(pkt.bitstream, pkt.bitstream_size, RN_VENC_H264,
                                                              avcc, cap, NULL);
            CHECK(n > 4);
            size_t len = (size_t)n;
            CMBlockBufferRef block = NULL;
            CHECK(!CMBlockBufferCreateWithMemoryBlock(NULL, NULL, len, NULL, NULL, 0, len, 0, &block));
            CHECK(!CMBlockBufferReplaceDataBytes(avcc, block, 0, len));
            CMSampleTimingInfo timing = {CMTimeMake(1,60), CMTimeMake(i,60), kCMTimeInvalid};
            CMSampleBufferRef sb = NULL;
            CHECK(!CMSampleBufferCreateReady(NULL, block, fmt, 1, 1, &timing, 1, &len, &sb));
            CHECK(!VTDecompressionSessionDecodeFrame(decoder, sb, 0, (void *)(uintptr_t)i, NULL));
            CFRelease(sb);
            CFRelease(block);
            printf("frame %u %s %zu bytes\n", i, idr ? "IDR" : "P", pkt.bitstream_size);
        }
        CHECK(!VTDecompressionSessionFinishDelayedFrames(decoder));
        CHECK(!VTDecompressionSessionWaitForAsynchronousFrames(decoder));
        CHECK(__atomic_load_n(&seen, __ATOMIC_RELAXED) == (1u << frames) - 1);
        VTDecompressionSessionInvalidate(decoder);
        CFRelease(decoder);
        CFRelease(fmt);
        free(avcc);
        free(pkt.bitstream);
        CVPixelBufferRelease(src);
        rn_gva_vcn_close(stream);
        puts("PASS IOSurface -> VCN H.264 -> VT decode, 4/4 moving pattern");
    }
    return 0;
}
