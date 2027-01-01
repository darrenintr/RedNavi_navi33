// SPDX-License-Identifier: BSD-3-Clause
// Decode one video track through the standalone RedNavi backend. Write tight
// NV12/P010 to stdout in display order for comparison with a software decoder.
#import <AVFoundation/AVFoundation.h>
#include "rn_cv_video.h"
#include "rn_cm_video_packet.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    unsigned frames;
    CMTime lastPTS;
    bool failed;
} Output;

static void emit(void *ctx, void *opaque, uint32_t w, uint32_t h, uint32_t depth,
                 const uint8_t *y, size_t ys, const uint8_t *uv, size_t uvs) {
    Output *out = ctx;
    CMTime *pts = opaque;
    if (!pts || (CMTIME_IS_NUMERIC(out->lastPTS) && CMTimeCompare(*pts, out->lastPTS) < 0)) {
        out->failed = true;
        return;
    }
    out->lastPTS = *pts;
    size_t bytes = depth == 10 ? 2 : 1;
    size_t yrow = w * bytes, uvrow = ((w + 1) / 2) * 2 * bytes;
    if (ys < yrow || uvs < uvrow) { out->failed = true; return; }
    for (unsigned i = 0; i < h; i++)
        if (fwrite(y + i * ys, 1, yrow, stdout) != yrow) out->failed = true;
    for (unsigned i = 0; i < (h + 1) / 2; i++)
        if (fwrite(uv + i * uvs, 1, uvrow, stdout) != uvrow) out->failed = true;
    out->frames++;
}

static bool cpu_output;

static int emit_surface(void *ctx, void *opaque, rn_vk_video_picture_t *picture,
                        uint32_t width, uint32_t height, uint32_t depth) {
    NSDictionary *attrs = cpu_output ? @{} : @{
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (__bridge NSString *)kCVPixelBufferExtendedPixelsBottomKey: @(rn_cv_video_padding_rows(width, depth)),
    };
    OSType fmt = depth == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange :
                               kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(NULL, width, height, fmt, (__bridge CFDictionaryRef)attrs, &pb))
        return -ENOMEM;
    int rc = cpu_output && CVPixelBufferGetIOSurface(pb) ? -EIO :
             rn_cv_transfer_picture(picture, pb, width, height, depth);
    if (!rc) {
        if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly)) rc = -EIO;
        else {
            emit(ctx, opaque, width, height, depth, CVPixelBufferGetBaseAddressOfPlane(pb, 0),
                 CVPixelBufferGetBytesPerRowOfPlane(pb, 0), CVPixelBufferGetBaseAddressOfPlane(pb, 1),
                 CVPixelBufferGetBytesPerRowOfPlane(pb, 1));
            CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        }
    }
    CVPixelBufferRelease(pb);
    return rc;
}

static int64_t stamp(CMTime t) {
    return CMTIME_IS_NUMERIC(t) ? CMTimeConvertScale(t, 1000000, kCMTimeRoundingMethod_Default).value : INT64_MIN;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc > 1 && !strcmp(argv[1], "--cpu-output")) { cpu_output = true; argc--; argv++; }
        if (argc != 3) { fprintf(stderr, "usage: rn_decode_vector [--cpu-output] ICD_DIRECTORY INPUT.mp4 > output.yuv\n"); return 2; }
        AVAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(argv[2])] options:nil];
        AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
        if (!track) return 1;
        AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:nil];
        AVAssetReaderTrackOutput *src = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
        [reader addOutput:src];
        if (![reader startReading]) return 1;
        rn_vk_video_caps_t caps;
        rn_vk_video_ctx_t *vk = rn_vk_video_open(argv[1], &caps);
        fprintf(stderr, "%s: %s (codec mask %#x)\n", caps.device_name, caps.status_reason, caps.codecs_mask);
        rn_vk_video_session_t *decoder = NULL;
        Output out = {.lastPTS = kCMTimeInvalid};
        int rc = 0;
        CMSampleBufferRef sample;
        while (!rc && (sample = [src copyNextSampleBuffer])) {
            @autoreleasepool {
                if (!CMSampleBufferGetNumSamples(sample)) { CFRelease(sample); continue; }
                CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample);
                if (!decoder) {
                    NSDictionary *types = @{@((uint32_t)'avc1'): @(RN_VDEC_H264), @((uint32_t)'hvc1'): @(RN_VDEC_HEVC),
                                            @((uint32_t)'hev1'): @(RN_VDEC_HEVC), @((uint32_t)'vp09'): @(RN_VDEC_VP9), @((uint32_t)'av01'): @(RN_VDEC_AV1)};
                    NSNumber *codec = types[@(CMFormatDescriptionGetMediaSubType(fmt))];
                    NSDictionary *atoms = (__bridge NSDictionary *)CMFormatDescriptionGetExtension(fmt,
                                             kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
                    NSData *extra = atoms[@"avcC"] ?: atoms[@"hvcC"] ?: atoms[@"av1C"];
                    CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(fmt);
                    rn_vk_video_config_t cfg = {.codec = codec.intValue, .width = d.width, .height = d.height,
                                                .extradata = extra.bytes, .extradata_size = extra.length};
                    rc = codec ? rn_vk_video_session_create(vk, &cfg, &decoder) : -1;
                    if (!rc) rn_vk_video_set_picture_output(decoder, emit_surface, &out);
                }
                CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
                size_t len = data ? CMBlockBufferGetDataLength(data) : 0;
                if (!len || CMSampleBufferGetNumSamples(sample) != 1) fprintf(stderr, "buffer length %zu samples %ld\n", len, (long)CMSampleBufferGetNumSamples(sample));
                rn_vk_video_packet_t *packet = NULL;
                if (!rc && (!len || CMSampleBufferGetNumSamples(sample) != 1)) rc = -1;
                if (!rc) rc = rn_cm_video_packet(vk, data, len, &packet, NULL);
                if (!rc) {
                    CMTime *pts = malloc(sizeof(*pts));
                    if (!pts) {
                        rn_vk_video_packet_release(vk, packet);
                        CFRelease(sample);
                        rc = -ENOMEM;
                        break;
                    }
                    *pts = CMSampleBufferGetPresentationTimeStamp(sample);
                    NSArray *attrs = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
                    BOOL key = ![attrs.firstObject[(__bridge NSString *)kCMSampleAttachmentKey_NotSync] boolValue];
                    rc = rn_vk_video_decode_submit_packet(decoder, packet, key, stamp(*pts),
                            stamp(CMSampleBufferGetDecodeTimeStamp(sample)), pts, free, emit, &out);
                    rn_vk_video_packet_release(vk, packet);
                }
            }
            CFRelease(sample);
        }
        if (!rc && reader.status == AVAssetReaderStatusCompleted)
            rc = rn_vk_video_decode_flush(decoder, emit, &out);
        else if (!rc) { NSLog(@"reader failed %@", reader.error); rc = -1; }
        fprintf(stderr, "%u frames, rc %d, timestamp/output error %d\n", out.frames, rc, out.failed);
        rn_vk_video_session_destroy(decoder);
        rn_vk_video_close(vk);
        return rc || !out.frames || out.failed || fflush(stdout);
    }
}
