// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once

#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include "rn_vk_video.h"

typedef enum { RNVideoToolbox, RNMediaExtension } RNVideoClient;

static inline bool rn_cm_codec(CMVideoCodecType type, rn_vk_video_codec_t *out) {
    rn_vk_video_codec_t codec;
    switch (type) {
        case kCMVideoCodecType_H264: codec = RN_VDEC_H264; break;
        case kCMVideoCodecType_HEVC:
        case 'hev1':                 codec = RN_VDEC_HEVC; break;
        case kCMVideoCodecType_VP9:  codec = RN_VDEC_VP9; break;
        case kCMVideoCodecType_AV1:  codec = RN_VDEC_AV1; break;
        default: return false;
    }
    if (out) *out = codec;
    return true;
}

static inline OSType rn_cm_pixel_format(uint32_t depth, BOOL full) {
    if (depth == 10) return full ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                                : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    return full ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

static inline void rn_cm_append_sets(NSMutableData *out, NSArray<NSData *> *sets, NSUInteger count) {
    for (NSUInteger i = 0; i < count; i++) {
        NSData *data = sets[i];
        uint16_t length = CFSwapInt16HostToBig((uint16_t)data.length);
        [out appendBytes:&length length:sizeof(length)];
        [out appendData:data];
    }
}

static inline NSData *rn_cm_avcc(NSArray<NSData *> *spsSets, NSArray<NSData *> *ppsSets, uint8_t lengthField) {
    if (!spsSets.count || !ppsSets.count) return nil;
    NSData *sps = spsSets[0];
    const uint8_t *bytes = sps.bytes;
    uint8_t spsCount = (uint8_t)MIN(spsSets.count, 31u);
    uint8_t ppsCount = (uint8_t)MIN(ppsSets.count, 255u);
    uint8_t header[] = {1, sps.length > 1 ? bytes[1] : 0x64,
                        sps.length > 2 ? bytes[2] : 0, sps.length > 3 ? bytes[3] : 0x28,
                        lengthField, 0xe0 | spsCount};
    NSMutableData *out = [NSMutableData dataWithBytes:header length:sizeof(header)];
    rn_cm_append_sets(out, spsSets, spsCount);
    [out appendBytes:&ppsCount length:1];
    rn_cm_append_sets(out, ppsSets, ppsCount);
    return out;
}

static inline NSData *rn_cm_hvcc(NSMutableArray<NSData *> *const sets[3], uint8_t lengthField,
                                 RNVideoClient client) {
    uint8_t header[23] = { [0] = 1, [1] = 1, [12] = 93, [21] = lengthField };
    // The bridge advertises 4:2:0 and 8-bit defaults. MediaExtension has
    // historically left these fields zero and detects depth separately.
    if (client == RNVideoToolbox) {
        header[13] = 0xf0;
        header[15] = 0xfc;
        header[16] = 0xfd;
        header[17] = header[18] = 0xf8;
    }
    for (unsigned i = 0; i < 3; i++) header[22] += sets[i].count != 0;
    NSMutableData *out = [NSMutableData dataWithBytes:header length:sizeof(header)];
    for (unsigned i = 0; i < 3; i++) {
        if (!sets[i].count) continue;
        uint8_t type = 0x80 | (32 + i);
        uint16_t n = CFSwapInt16HostToBig((uint16_t)sets[i].count);
        [out appendBytes:&type length:1];
        [out appendBytes:&n length:sizeof(n)];
        rn_cm_append_sets(out, sets[i], sets[i].count);
    }
    return out;
}

// Reconstruct avcC or hvcC only when CoreMedia has no matching sample entry.
// H.264 uses SPS/PPS (7,8), HEVC uses VPS/SPS/PPS (32,33,34).
static inline NSData *rn_cm_config_from_sets(CMVideoFormatDescriptionRef fmt, BOOL hevc,
                                              RNVideoClient client) {
    __typeof__(&CMVideoFormatDescriptionGetH264ParameterSetAtIndex) get =
        CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
    if (hevc) {
        if (@available(macOS 10.13, *)) get = CMVideoFormatDescriptionGetHEVCParameterSetAtIndex;
        else return nil;
    }
    size_t count = 0;
    int length = 4;
    const unsigned groups = hevc ? 3 : 2;
    const unsigned firstType = hevc ? 32 : 7;
    if (get(fmt, 0, NULL, NULL, &count, &length) != noErr || count < groups) return nil;
    NSMutableArray<NSData *> *sets[3] = {};
    for (unsigned i = 0; i < groups; i++) sets[i] = [NSMutableArray array];
    for (size_t i = 0; i < count; i++) {
        const uint8_t *bytes = NULL;
        size_t size = 0;
        if (get(fmt, i, &bytes, &size, NULL, NULL) != noErr || !bytes || !size) continue;
        unsigned type = hevc ? (bytes[0] >> 1) & 0x3f : bytes[0] & 0x1f;
        if (type >= firstType && type < firstType + groups)
            [sets[type - firstType] addObject:[NSData dataWithBytes:bytes length:size]];
    }

    uint8_t lengthField = 0xfc | (length >= 1 && length <= 4 ? length - 1 : 3);
    return hevc ? rn_cm_hvcc(sets, lengthField, client) : rn_cm_avcc(sets[0], sets[1], lengthField);
}

static inline NSData *rn_cm_extradata(CMVideoFormatDescriptionRef fmt, rn_vk_video_codec_t codec,
                                       RNVideoClient client) {
    if (!fmt) return nil;
    NSString *key;
    switch (codec) {
        case RN_VDEC_H264: key = @"avcC"; break;
        case RN_VDEC_HEVC: key = @"hvcC"; break;
        case RN_VDEC_VP9:  key = @"vpcC"; break;
        case RN_VDEC_AV1:  key = @"av1C"; break;
        default: return nil;
    }
    NSDictionary *exts = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmt);
    NSDictionary *atoms = exts[(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    NSData *atom = [atoms isKindOfClass:[NSDictionary class]] ? atoms[key] : nil;
    if ([atom isKindOfClass:[NSData class]]) return client == RNVideoToolbox ? [atom copy] : atom;
    if (codec != RN_VDEC_H264 && codec != RN_VDEC_HEVC) return nil;
    return rn_cm_config_from_sets(fmt, codec == RN_VDEC_HEVC, client);
}

static inline NSDictionary<NSString *, id> *rn_cm_colors(CMVideoFormatDescriptionRef fmtDesc,
                                                         BOOL *fullRangeOut, RNVideoClient client) {
    if (!fmtDesc) return @{};
    NSDictionary *exts = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmtDesc);
    if (!exts) return @{};
    NSMutableDictionary<NSString *, id> *out = [NSMutableDictionary dictionary];
    struct { CFStringRef cmKey; CFStringRef cvKey; } map[] = {
        {kCMFormatDescriptionExtension_MasteringDisplayColorVolume, kCVImageBufferMasteringDisplayColorVolumeKey},
        {kCMFormatDescriptionExtension_ContentLightLevelInfo, kCVImageBufferContentLightLevelInfoKey},
        {kCMFormatDescriptionExtension_CleanAperture, kCVImageBufferCleanApertureKey},
        {kCMFormatDescriptionExtension_PixelAspectRatio, kCVImageBufferPixelAspectRatioKey},
        {kCMFormatDescriptionExtension_ColorPrimaries, kCVImageBufferColorPrimariesKey},
        {kCMFormatDescriptionExtension_TransferFunction, kCVImageBufferTransferFunctionKey},
        {kCMFormatDescriptionExtension_YCbCrMatrix, kCVImageBufferYCbCrMatrixKey},
        {kCMFormatDescriptionExtension_ChromaLocationTopField, kCVImageBufferChromaLocationTopFieldKey},
        {kCMFormatDescriptionExtension_ChromaLocationBottomField, kCVImageBufferChromaLocationBottomFieldKey},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        id v = exts[(__bridge NSString *)map[i].cmKey];
        if (v) out[(__bridge NSString *)map[i].cvKey] = v;
    }
    if (fullRangeOut) {
        NSNumber *fr = exts[(__bridge NSString *)kCMFormatDescriptionExtension_FullRangeVideo];
        if ([fr isKindOfClass:[NSNumber class]]) *fullRangeOut = fr.boolValue;
        else if (client == RNMediaExtension) *fullRangeOut = NO;
    }
    return out;
}

static inline void rn_cm_attach_colors(CVPixelBufferRef pb, NSDictionary<NSString *, id> *colors) {
    if (!pb || !colors.count) return;
    for (NSString *k in colors) {
        id v = colors[k];
        if (v) CVBufferSetAttachment(pb, (__bridge CFStringRef)k, (__bridge CFTypeRef)v, kCVAttachmentMode_ShouldPropagate);
    }
}
