// SPDX-License-Identifier: BSD-3-Clause
// Offscreen input and output check. No AppleGVA registration or screen access.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <errno.h>
#include "rn_gva_vcn.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #x); exit(1); } } while (0)
enum { width = 1920, height = 1080, frames = 8, columns = 5, columnWidth = width / columns };
static const OSType nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
static const OSType fullNV12 = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
static const OSType uyvy = kCVPixelFormatType_422YpCbCr8;
static const OSType bgra = kCVPixelFormatType_32BGRA;

typedef struct {
    OSType format;
    unsigned seen;
} DecodeCheck;

static CVPixelBufferRef makeBuffer(OSType format, int h) {
    CVPixelBufferRef b = NULL;
    NSDictionary *attrs = @{
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (__bridge NSString *)kCVPixelBufferBytesPerRowAlignmentKey: @1024
    };
    CHECK(!CVPixelBufferCreate(NULL, width, h, format, (__bridge CFDictionaryRef)attrs, &b));
    CHECK(CVPixelBufferGetIOSurface(b));
    return b;
}

static unsigned stripe(unsigned frame) { return (frame ? frame - 1 : 0) % columns; }
static int64_t timestamp(unsigned frame) { return 1000 + 2 * frame + (frame >= 4 ? 9 : 0); }

static uint8_t pattern(unsigned frame, int x, int row, uint32_t *noise, bool full) {
    if (row < 96) {
        // Keep the first two frames identical and expose QP through their
        // IDR payload sizes.
        *noise = *noise * 1664525u + 1013904223u;
        return 48 + (*noise >> 25);
    }
    if (full) {
        if (x >= width - 64) return 255;
        if (x >= width - 128) return 0;
    }
    int left = columnWidth * (int)stripe(frame);
    bool bright = x >= left && x < left + 256;
    return full ? (bright ? 214 : 37) : (bright ? 200 : 48);
}

static void fill(CVPixelBufferRef src, unsigned frame, OSType format) {
    CHECK(!CVPixelBufferLockBaseAddress(src, 0));
    uint32_t noise = 1;
    if (format == nv12 || format == fullNV12) {
        bool full = format == fullNV12;
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(src, 0);
        uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(src, 0);
        for (int r = 0; r < height; ++r) {
            uint8_t *row = y + stride * r;
            for (int x = 0; x < width; ++x) row[x] = pattern(frame, x, r, &noise, full);
        }
        stride = CVPixelBufferGetBytesPerRowOfPlane(src, 1);
        uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(src, 1);
        for (int r = 0; r < height / 2; ++r) {
            uint8_t *row = uv + stride * r;
            for (int x = 0; x < width; x += 2) {
                row[x] = full ? 1 : 76;
                row[x + 1] = full ? 255 : 180;
            }
        }
    } else {
        size_t stride = CVPixelBufferGetBytesPerRow(src);
        uint8_t *data = CVPixelBufferGetBaseAddress(src);
        for (int r = 0; r < height; ++r) {
            uint8_t *row = data + stride * r;
            if (format == uyvy) {
                for (int x = 0; x < width; x += 2) {
                    row[x * 2] = r & 1 ? 108 : 36;
                    row[x * 2 + 1] = pattern(frame, x, r, &noise, false);
                    row[x * 2 + 2] = r & 1 ? 164 : 212;
                    row[x * 2 + 3] = pattern(frame, x + 1, r, &noise, false);
                }
            } else {
                for (int x = 0; x < width; ++x) {
                    uint8_t grey = pattern(frame, x, r, &noise, true);
                    row[x * 4]     = x < width - 128 ? grey : 48;
                    row[x * 4 + 1] = x < width - 128 ? grey : 96;
                    row[x * 4 + 2] = x < width - 128 ? grey : 192;
                    row[x * 4 + 3] = 255;
                }
            }
        }
    }
    CHECK(!CVPixelBufferUnlockBaseAddress(src, 0));
}

static void decoded(void *context, void *source, OSStatus rc, VTDecodeInfoFlags flags, CVImageBufferRef img,
                    CMTime pts, CMTime duration) {
    (void)duration;
    DecodeCheck *check = context;
    unsigned frame = (unsigned)(uintptr_t)source;
    CHECK(!rc && img && !(flags & kVTDecodeInfo_FrameDropped) && frame < frames);
    CHECK(!CMTimeCompare(pts, CMTimeMake(timestamp(frame), 120)));
    CHECK(CVPixelBufferGetWidth(img) == width && CVPixelBufferGetHeight(img) == height);
    CHECK(!CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly));
    CHECK(CVPixelBufferGetPlaneCount(img) == 2);
    const uint8_t *row = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 0) +
                         512 * CVPixelBufferGetBytesPerRowOfPlane(img, 0);
    for (unsigned j = 0; j < columns; ++j)
        CHECK(abs(row[128 + columnWidth * j] - (stripe(frame) == j ? 200 : 48)) < 12);
    const uint8_t *uv = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(img, 1) +
                        256 * CVPixelBufferGetBytesPerRowOfPlane(img, 1);
    if (check->format == fullNV12) {
        CHECK(abs(row[width - 96] - 16) < 8 && abs(row[width - 32] - 235) < 8);
        CHECK(abs(uv[128] - 16) < 8 && abs(uv[129] - 240) < 8);
    } else if (check->format == uyvy) {
        CHECK(abs(uv[128] - 72) < 8 && abs(uv[129] - 188) < 8);
    } else if (check->format == bgra) {
        CHECK(abs(row[width - 64] - 113) < 8);
        CHECK(abs(uv[width - 64] - 97) < 8 && abs(uv[width - 63] - 172) < 8);
    } else {
        CHECK(abs(uv[128] - 76) < 8 && abs(uv[129] - 180) < 8);
    }
    CHECK(!CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly));
    unsigned old = __atomic_fetch_or(&check->seen, 1u << frame, __ATOMIC_RELAXED);
    CHECK(!(old & (1u << frame)));
}

static CMVideoFormatDescriptionRef formatDescription(rn_vk_venc_codec_t codec, const rn_vk_venc_frame_out_t *pkt) {
    const uint8_t *sets[4];
    size_t lengths[4];
    int n = rn_vk_venc_extract_param_sets(codec, pkt->bitstream, pkt->bitstream_size, sets, lengths, 4);
    CMVideoFormatDescriptionRef format = NULL;
    if (codec == RN_VENC_HEVC) {
        CHECK(n == 3);
        CHECK(!CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, sets, lengths, 4, NULL, &format));
        CHECK(CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC);
    } else {
        CHECK(n == 2);
        CHECK(!CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, sets, lengths, 4, &format));
        CHECK(CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_H264);
    }
    return format;
}

static void roundTrip(const char *icd, rn_vk_venc_codec_t codec, OSType format, const char *formatName) {
    const char *codecName = codec == RN_VENC_HEVC ? "HEVC" : "H.264";
    rn_gva_vcn *stream = NULL;
    int rc = codec == RN_VENC_H264 ? rn_gva_vcn_open(&stream, icd, width, height, 60, 1, 26)
                                  : rn_gva_vcn_open_codec(&stream, icd, codec, width, height, 60, 1, 26);
    if (rc) fprintf(stderr, "VCN %s open returned %d\n", codecName, rc);
    CHECK(!rc && stream);
    CVPixelBufferRef src = makeBuffer(format, height);
    CVPixelBufferRef wrongFormat = makeBuffer(kCVPixelFormatType_32ARGB, height);
    CVPixelBufferRef wrongSize = makeBuffer(format, height - 2);
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(src);
    bool planar = format == nv12 || format == fullNV12;
    CHECK(planar ? IOSurfaceGetBytesPerRowOfPlane(surface, 0) > width &&
                   IOSurfaceGetBytesPerRowOfPlane(surface, 1) > width
                 : IOSurfaceGetBytesPerRow(surface) > width * (format == bgra ? 4 : 2));
    NSDictionary *badProps = @{
        (__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @1, (__bridge NSString *)kIOSurfacePixelFormat: @(format)
    };
    IOSurfaceRef malformed = IOSurfaceCreate((__bridge CFDictionaryRef)badProps);
    CHECK(malformed && IOSurfaceGetPlaneCount(malformed) == 0);
    const size_t cap = 8u << 20;
    rn_vk_venc_frame_out_t pkt = {.bitstream = malloc(cap), .bitstream_cap = cap};
    uint8_t *sampleBytes = malloc(cap);
    CHECK(pkt.bitstream && sampleBytes);
    CHECK(rn_gva_vcn_set_qp(stream, 0) == -EINVAL && rn_gva_vcn_set_qp(stream, 52) == -EINVAL);
    CHECK(rn_gva_vcn_encode(stream, surface, 0, true, NULL) == -EINVAL);
    CHECK(rn_gva_vcn_encode(stream, NULL, 0, true, &pkt) == -EINVAL && !pkt.bitstream_size);
    CHECK(rn_gva_vcn_encode(stream, surface, 0, false, &pkt) == -EINVAL && !pkt.bitstream_size);
    DecodeCheck check = {.format = format};
    CMVideoFormatDescriptionRef fmt = NULL;
    VTDecompressionSessionRef decoder = NULL;
    int largeIDR = 0;
    for (unsigned i = 0; i < frames; ++i) {
        if (i == 3) {
            CHECK(rn_gva_vcn_encode(stream, CVPixelBufferGetIOSurface(wrongFormat), timestamp(i), false, &pkt) == -ENOTSUP);
            CHECK(!pkt.bitstream_size && !pkt.is_keyframe);
            CHECK(rn_gva_vcn_encode(stream, CVPixelBufferGetIOSurface(wrongSize), timestamp(i), false, &pkt) == -ENOTSUP);
            CHECK(!pkt.bitstream_size && !pkt.is_keyframe);
            CHECK(rn_gva_vcn_encode(stream, malformed, timestamp(i), false, &pkt) == (planar ? -ENOTSUP : -EINVAL));
            CHECK(!pkt.bitstream_size && !pkt.is_keyframe);
        }
        fill(src, i, format);
        const uint32_t qp = i == 0 ? 18 : i == 1 ? 36 : 26;
        CHECK(!rn_gva_vcn_set_qp(stream, qp));
        bool idr = i <= 1 || i == 5;
        rc = rn_gva_vcn_encode(stream, surface, timestamp(i), idr, &pkt);
        if (rc) fprintf(stderr, "VCN %s %s frame %u returned %d\n", codecName, formatName, i, rc);
        CHECK(!rc && pkt.bitstream_size && pkt.is_keyframe == idr && pkt.pts == timestamp(i));
        CHECK(pkt.dts == pkt.pts && pkt.frame_type == (idr ? RN_VENC_FRAME_IDR : RN_VENC_FRAME_P));
        if (idr) {
            CMVideoFormatDescriptionRef cfg = formatDescription(codec, &pkt);
            if (!fmt) {
                fmt = cfg;
                VTDecompressionOutputCallbackRecord callback = {decoded, &check};
                NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(nv12)};
                NSDictionary *spec = @{
                    (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO
                };
                CHECK(!VTDecompressionSessionCreate(NULL, fmt, (__bridge CFDictionaryRef)spec,
                     (__bridge CFDictionaryRef)attrs, &callback, &decoder));
            } else {
                CHECK(CMFormatDescriptionEqual(fmt, cfg));
                CFRelease(cfg);
            }
        }
        int n = rn_vk_venc_annexb_to_length_prefixed_vcl(pkt.bitstream, pkt.bitstream_size, codec,
                                                        sampleBytes, cap, NULL);
        CHECK(n > 4);
        if (i == 0) largeIDR = n;
        if (i == 1) CHECK(n < largeIDR);
        size_t len = (size_t)n;
        CMBlockBufferRef block = NULL;
        CHECK(!CMBlockBufferCreateWithMemoryBlock(NULL, NULL, len, NULL, NULL, 0, len, 0, &block));
        CHECK(!CMBlockBufferReplaceDataBytes(sampleBytes, block, 0, len));
        CMSampleTimingInfo timing = {CMTimeMake(timestamp(i + 1) - timestamp(i), 120),
                                     CMTimeMake(timestamp(i), 120), kCMTimeInvalid};
        CMSampleBufferRef sb = NULL;
        CHECK(!CMSampleBufferCreateReady(NULL, block, fmt, 1, 1, &timing, 1, &len, &sb));
        if (!idr) {
            CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sb, true);
            CHECK(attachments && CFArrayGetCount(attachments) == 1);
            CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
            CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
        }
        CHECK(!VTDecompressionSessionDecodeFrame(decoder, sb, 0, (void *)(uintptr_t)i, NULL));
        CFRelease(sb);
        CFRelease(block);
        printf("%s %s frame %u %s QP %u %u bytes\n", codecName, formatName, i, idr ? "IDR" : "P", qp, (unsigned)n);
    }
    CHECK(!VTDecompressionSessionFinishDelayedFrames(decoder));
    CHECK(!VTDecompressionSessionWaitForAsynchronousFrames(decoder));
    CHECK(__atomic_load_n(&check.seen, __ATOMIC_RELAXED) == (1u << frames) - 1);
    VTDecompressionSessionInvalidate(decoder);
    CFRelease(decoder);
    CFRelease(fmt);

    // If output is lost after submission, later P frames cannot be delivered
    // on that reference chain. Reject them until the caller opens a new stream.
    pkt.bitstream_cap = 1;
    CHECK(rn_gva_vcn_encode(stream, surface, timestamp(frames), false, &pkt) == -ENOSPC);
    CHECK(!pkt.bitstream_size && !pkt.is_keyframe);
    pkt.bitstream_cap = cap;
    CHECK(rn_gva_vcn_encode(stream, surface, timestamp(frames + 1), false, &pkt) == -EIO);
    CHECK(rn_gva_vcn_set_qp(stream, 26) == -EIO);
    free(sampleBytes);
    free(pkt.bitstream);
    CVPixelBufferRelease(wrongSize);
    CVPixelBufferRelease(wrongFormat);
    CVPixelBufferRelease(src);
    CFRelease(malformed);
    rn_gva_vcn_close(stream);
    printf("PASS %s IOSurface -> VCN %s -> VT software decode, %u/%u moving pattern\n",
           formatName, codecName, frames, frames);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 2);
        rn_gva_vcn *stream = NULL;
        CHECK(rn_gva_vcn_open(&stream, argv[1], width - 1, height, 60, 1, 26) == -EINVAL && !stream);
        CHECK(rn_gva_vcn_open_codec(&stream, argv[1], RN_VENC_HEVC, width, height, 0, 1, 26) == -EINVAL && !stream);
        CHECK(rn_gva_vcn_open_codec(&stream, argv[1], RN_VENC_AV1, width, height, 60, 1, 26) == -ENOTSUP && !stream);
        CHECK(rn_gva_vcn_set_qp(NULL, 26) == -EINVAL);
        const OSType formats[] = {nv12, fullNV12, uyvy, bgra};
        const char *names[] = {"420v", "420f", "2vuy", "BGRA"};
        for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
            roundTrip(argv[1], RN_VENC_H264, formats[i], names[i]);
            roundTrip(argv[1], RN_VENC_HEVC, formats[i], names[i]);
        }
    }
    return 0;
}
