// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// macOS MediaExtension (MEVideoDecoderExtension / MEVideoDecoder) and VideoToolbox
// plug-in implementation for RedNavi VCN 4.0 hardware video decode.

#import "RedNaviVideoDecoder.h"
#import "rn_cv_video.h"
#import <IOSurface/IOSurface.h>
#import <os/log.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

static os_log_t rnVideoLog(void) {
    static os_log_t logObj;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        logObj = os_log_create("org.rednavi.video", "mediaextension");
    });
    return logObj;
}

static int64_t rnCMTimeToUs(CMTime t) {
    return CMTIME_IS_NUMERIC(t) ? CMTimeConvertScale(t, 1000000, kCMTimeRoundingMethod_Default).value : INT64_MIN;
}

static NSError *rnVideoMakeError(NSInteger code, NSString *reason) {
#if RN_HAVE_MEDIA_EXTENSION_SDK
    if (@available(macOS 14.0, *)) {
        return [NSError errorWithDomain:MediaExtensionErrorDomain
                                   code:code
                               userInfo:@{NSLocalizedDescriptionKey: reason ?: @"RedNavi video decode error"}];
    }
#endif
    return [NSError errorWithDomain:@"org.rednavi.videodecoder"
                               code:code
                           userInfo:@{NSLocalizedDescriptionKey: reason ?: @"RedNavi video decode error"}];
}

static bool rnMapCodecType(CMVideoCodecType codecType, rn_vk_video_codec_t *outCodec) {
    switch (codecType) {
        case kCMVideoCodecType_H264:
            if (outCodec) *outCodec = RN_VDEC_H264;
            return true;
        case kCMVideoCodecType_HEVC:
        case 'hev1':
            if (outCodec) *outCodec = RN_VDEC_HEVC;
            return true;
        case kCMVideoCodecType_VP9:
            if (outCodec) *outCodec = RN_VDEC_VP9;
            return true;
        case kCMVideoCodecType_AV1:
            if (outCodec) *outCodec = RN_VDEC_AV1;
            return true;
        default:
            return false;
    }
}

static NSData * _Nullable rnBuildAvccFromFmt(CMVideoFormatDescriptionRef fmt) {
    size_t paramCount = 0;
    int nalLen = 4;
    if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, 0, NULL, NULL, &paramCount, &nalLen) != noErr ||
        paramCount < 2)
        return nil;
    NSMutableArray<NSData *> *spsList = [NSMutableArray array];
    NSMutableArray<NSData *> *ppsList = [NSMutableArray array];
    for (size_t i = 0; i < paramCount; i++) {
        const uint8_t *ptr = NULL;
        size_t sz = 0;
        if (CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fmt, i, &ptr, &sz, NULL, NULL) == noErr &&
            ptr && sz > 0) {
            uint8_t ntype = (uint8_t)(ptr[0] & 0x1fu);
            NSData *d = [NSData dataWithBytes:ptr length:sz];
            if (ntype == 7) [spsList addObject:d];
            else if (ntype == 8) [ppsList addObject:d];
        }
    }
    if (spsList.count == 0 || ppsList.count == 0) return nil;
    NSData *sps0 = spsList[0];
    const uint8_t *s0 = (const uint8_t *)sps0.bytes;
    uint8_t hdr[6] = {
        0x01,
        sps0.length > 1 ? s0[1] : 0x64,
        sps0.length > 2 ? s0[2] : 0x00,
        sps0.length > 3 ? s0[3] : 0x28,
        (uint8_t)(0xfcu | (uint8_t)((nalLen >= 1 && nalLen <= 4 ? nalLen - 1 : 3) & 3u)),
        (uint8_t)(0xe0u | (uint8_t)(MIN(spsList.count, 31u) & 0x1fu)),
    };
    NSMutableData *out = [NSMutableData dataWithBytes:hdr length:sizeof(hdr)];
    for (NSUInteger i = 0; i < MIN(spsList.count, 31u); i++) {
        NSData *s = spsList[i];
        uint16_t be = CFSwapInt16HostToBig((uint16_t)s.length);
        [out appendBytes:&be length:2];
        [out appendData:s];
    }
    uint8_t ppsCnt = (uint8_t)MIN(ppsList.count, 255u);
    [out appendBytes:&ppsCnt length:1];
    for (NSUInteger i = 0; i < ppsCnt; i++) {
        NSData *p = ppsList[i];
        uint16_t be = CFSwapInt16HostToBig((uint16_t)p.length);
        [out appendBytes:&be length:2];
        [out appendData:p];
    }
    return out;
}

static NSData * _Nullable rnBuildHvccFromFmt(CMVideoFormatDescriptionRef fmt) {
    if (@available(macOS 10.13, *)) {
        size_t paramCount = 0;
        int nalLen = 4;
        if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, 0, NULL, NULL, &paramCount, &nalLen) != noErr ||
            paramCount < 3)
            return nil;
        NSMutableArray<NSData *> *vps = [NSMutableArray array];
        NSMutableArray<NSData *> *sps = [NSMutableArray array];
        NSMutableArray<NSData *> *pps = [NSMutableArray array];
        for (size_t i = 0; i < paramCount; i++) {
            const uint8_t *ptr = NULL;
            size_t sz = 0;
            if (CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fmt, i, &ptr, &sz, NULL, NULL) == noErr &&
                ptr && sz > 0) {
                uint8_t ntype = (uint8_t)((ptr[0] >> 1) & 0x3fu);
                NSData *d = [NSData dataWithBytes:ptr length:sz];
                if (ntype == 32) [vps addObject:d];
                else if (ntype == 33) [sps addObject:d];
                else if (ntype == 34) [pps addObject:d];
            }
        }
        uint8_t hdr[23];
        memset(hdr, 0, sizeof(hdr));
        hdr[0] = 1; hdr[1] = 1; hdr[12] = 93;
        hdr[21] = (uint8_t)(0xfcu | (uint8_t)((nalLen >= 1 && nalLen <= 4 ? nalLen - 1 : 3) & 3u));
        hdr[22] = (uint8_t)((vps.count > 0 ? 1 : 0) + (sps.count > 0 ? 1 : 0) + (pps.count > 0 ? 1 : 0));
        NSMutableData *out = [NSMutableData dataWithBytes:hdr length:sizeof(hdr)];
        struct { uint8_t type; __unsafe_unretained NSArray<NSData *> *list; } arrays[3] = {
            {32, vps}, {33, sps}, {34, pps},
        };
        for (int a = 0; a < 3; a++) {
            if (arrays[a].list.count == 0) continue;
            uint8_t t = (uint8_t)(0x80u | (arrays[a].type & 0x3fu));
            uint16_t cnt = CFSwapInt16HostToBig((uint16_t)arrays[a].list.count);
            [out appendBytes:&t length:1];
            [out appendBytes:&cnt length:2];
            for (NSData *d in arrays[a].list) {
                uint16_t be = CFSwapInt16HostToBig((uint16_t)d.length);
                [out appendBytes:&be length:2];
                [out appendData:d];
            }
        }
        return out;
    }
    return nil;
}

static NSData * _Nullable rnExtractExtradata(CMVideoFormatDescriptionRef fmtDesc, CMVideoCodecType codecType) {
    if (!fmtDesc) return nil;
    NSDictionary *exts = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmtDesc);
    NSDictionary *atoms = exts[(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    if ([atoms isKindOfClass:[NSDictionary class]]) {
        if (codecType == kCMVideoCodecType_H264 && [atoms[@"avcC"] isKindOfClass:[NSData class]]) return atoms[@"avcC"];
        if ((codecType == kCMVideoCodecType_HEVC || codecType == 'hev1') && [atoms[@"hvcC"] isKindOfClass:[NSData class]]) return atoms[@"hvcC"];
        if ((codecType == kCMVideoCodecType_VP9 || codecType == 'vp09') && [atoms[@"vpcC"] isKindOfClass:[NSData class]]) return atoms[@"vpcC"];
        if ((codecType == kCMVideoCodecType_AV1 || codecType == 'av01') && [atoms[@"av1C"] isKindOfClass:[NSData class]]) return atoms[@"av1C"];
    }
    if (codecType == kCMVideoCodecType_H264) return rnBuildAvccFromFmt(fmtDesc);
    if (codecType == kCMVideoCodecType_HEVC || codecType == 'hev1') return rnBuildHvccFromFmt(fmtDesc);
    return nil;
}

static NSDictionary<NSString *, id> *rnExtractColorAttachments(CMVideoFormatDescriptionRef fmtDesc, BOOL *fullRangeOut) {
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
        *fullRangeOut = [fr isKindOfClass:[NSNumber class]] ? fr.boolValue : NO;
    }
    return out;
}

static uint32_t rnDetectBitDepth(CMVideoFormatDescriptionRef fmtDesc, rn_vk_video_codec_t codec, NSData * _Nullable extradata) {
    NSDictionary *exts = fmtDesc ? (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmtDesc) : nil;
    NSNumber *bpc = exts[(__bridge NSString *)kCMFormatDescriptionExtension_BitsPerComponent];
    if ([bpc isKindOfClass:[NSNumber class]] && bpc.unsignedIntValue >= 10u) return 10u;

    const uint8_t *b = (const uint8_t *)extradata.bytes;
    const size_t n = extradata.length;
    if (b && n > 0) {
        if (codec == RN_VDEC_HEVC && n >= 18u) {
            uint8_t profile = b[1] & 0x1fu;
            uint8_t lumaDepthMinus8 = b[17] & 0x07u;
            if (profile == 2u || lumaDepthMinus8 >= 2u) return 10u;
        } else if (codec == RN_VDEC_AV1 && n >= 4u) {
            // av1C byte 2: seq_profile[7:5], still_picture[4], reduced_still_picture[3], high_bitdepth[6] in byte 2?
            // ISO/IEC 14496-12 AV1CodecConfigurationRecord: byte 2 bit 6 is high_bitdepth.
            if ((b[2] & 0x40u) != 0u) return 10u;
        } else if (codec == RN_VDEC_VP9 && n >= 8u) {
            // vpcC FullBox: version(1)+flags(3)+profile(1)+level(1)+bitDepth[7:4]|chroma[3:1]|fullRange[0]
            uint8_t bitDepth = (b[6] >> 4) & 0x0fu;
            if (bitDepth >= 10u) return 10u;
        }
    }

    id tf = exts[(__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction];
    if (tf && ([tf isEqual:(__bridge id)kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ] ||
               [tf isEqual:(__bridge id)kCVImageBufferTransferFunction_ITU_R_2100_HLG])) {
        return 10u;
    }
    return 8u;
}

static void rnApplyColorAttachments(CVPixelBufferRef pb, NSDictionary<NSString *, id> * _Nullable colors) {
    if (!pb || !colors.count) return;
    for (NSString *k in colors) {
        id v = colors[k];
        if (v) CVBufferSetAttachment(pb, (__bridge CFStringRef)k, (__bridge CFTypeRef)v, kCVAttachmentMode_ShouldPropagate);
    }
}

@interface RedNaviVideoDecoderCore ()
@property (nonatomic, readonly) rn_vk_video_session_t * _Nullable vkSession;
- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                           borrowedContext:(rn_vk_video_ctx_t *)borrowedCtx
                                      caps:(const rn_vk_video_caps_t *)borrowedCaps
                               decodeOrder:(BOOL)decodeOrder
                                     error:(NSError * _Nullable * _Nullable)error;
@end

@implementation RedNaviVideoDecoderCore {
    rn_vk_video_ctx_t *_vkCtx;
    BOOL _ownsVkCtx;
    rn_vk_video_session_t *_vkSession;
    rn_vk_video_codec_t _rnCodec;
    uint32_t _bitDepth;
    BOOL _fullRange;
    uint8_t _nalLengthSize;
    NSData *_extradata;
    NSDictionary<NSString *, id> *_colorAttachments;
}

@synthesize bitDepth = _bitDepth;
@synthesize fullRange = _fullRange;
@synthesize colorAttachments = _colorAttachments;

- (rn_vk_video_session_t * _Nullable)vkSession {
    return _vkSession;
}

+ (BOOL)supportsCodecType:(CMVideoCodecType)codecType {
    return rnMapCodecType(codecType, NULL);
}

+ (void)probeCapabilities:(rn_vk_video_caps_t *)capsOut vkDir:(nullable NSString *)vkDir {
    if (!capsOut) return;
    memset(capsOut, 0, sizeof(*capsOut));
    rn_vk_video_ctx_t *ctx = rn_vk_video_open(vkDir.UTF8String, capsOut);
    if (ctx) rn_vk_video_close(ctx);
}

- (nullable instancetype)initCommonWithCodecType:(CMVideoCodecType)codecType
                               formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                                           vkDir:(nullable NSString *)vkDir
                                    sharedDevice:(const rn_vk_video_shared_device_t * _Nullable)sharedDevice
                                 borrowedContext:(rn_vk_video_ctx_t * _Nullable)borrowedCtx
                                    borrowedCaps:(const rn_vk_video_caps_t * _Nullable)borrowedCaps
                                     decodeOrder:(BOOL)decodeOrder
                                           error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) return nil;

    if (!rnMapCodecType(codecType, &_rnCodec)) {
        if (error) *error = rnVideoMakeError(-19320 /* MEErrorUnsupportedFeature */, @"Unsupported video codec FourCC");
        return nil;
    }
    if (!formatDescription) {
        if (error) *error = rnVideoMakeError(-19322 /* MEErrorInvalidParameter */, @"Missing CMVideoFormatDescription");
        return nil;
    }

    _codecType = codecType;
    _dimensions = CMVideoFormatDescriptionGetDimensions(formatDescription);
    if (_dimensions.width <= 0 || _dimensions.height <= 0) {
        _dimensions.width = 1920;
        _dimensions.height = 1080;
    }
    _nalLengthSize = (_rnCodec == RN_VDEC_H264 || _rnCodec == RN_VDEC_HEVC) ? 4u : 0u;
    _extradata = [rnExtractExtradata(formatDescription, codecType) copy];
    _colorAttachments = [rnExtractColorAttachments(formatDescription, &_fullRange) copy];
    _bitDepth = rnDetectBitDepth(formatDescription, _rnCodec, _extradata);

    if (_rnCodec == RN_VDEC_VP9 && _extradata.length >= 12u) {
        const uint8_t *vp = (const uint8_t *)_extradata.bytes;
        if (vp[0] == 1u) {
            uint8_t d = (uint8_t)(vp[6] >> 4);
            if (d == 8u || d == 10u) _bitDepth = d;
            if ((vp[6] & 1u) != 0u) _fullRange = YES;
        }
    }

    if (_extradata.length > 0 && (_rnCodec == RN_VDEC_H264 || _rnCodec == RN_VDEC_HEVC)) {
        rn_vk_video_extradata_info_t info;
        if (rn_vk_video_parse_extradata(_rnCodec, _extradata.bytes, _extradata.length, NULL, 0, &info) == 0 &&
            info.nal_length_size >= 1 && info.nal_length_size <= 4) {
            _nalLengthSize = info.nal_length_size;
        }
    }

    rn_vk_video_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    if (borrowedCtx && borrowedCaps) {
        _vkCtx = borrowedCtx;
        _ownsVkCtx = NO;
        caps = *borrowedCaps;
    } else {
        _vkCtx = sharedDevice
               ? rn_vk_video_open_shared(sharedDevice, vkDir.UTF8String, &caps)
               : rn_vk_video_open(vkDir.UTF8String, &caps);
        _ownsVkCtx = YES;
    }
    _statusReason = [NSString stringWithUTF8String:caps.status_reason];
    _hardwareQueueReady = NO;

    if (_vkCtx && caps.has_video_queue && (caps.codecs_mask & (1u << _rnCodec))) {
        if ((caps.max_width[_rnCodec] > 0 && (uint32_t)_dimensions.width > caps.max_width[_rnCodec]) ||
            (caps.max_height[_rnCodec] > 0 && (uint32_t)_dimensions.height > caps.max_height[_rnCodec])) {
            _statusReason = @"Video dimensions exceed VCN 4.0 hardware limits";
            return self;
        }
        BOOL supportsDepth = (_bitDepth == 8u) ? caps.nv12_supported[_rnCodec]
                                               : (_bitDepth == 10u && caps.p010_supported[_rnCodec]);
        if (!supportsDepth) {
            _statusReason = (_bitDepth > 8u)
                          ? @"10-bit P010 output not supported by hardware codec profile"
                          : @"8-bit NV12 output not supported by hardware codec profile";
            return self;
        }
        rn_vk_video_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.codec = _rnCodec;
        cfg.width = (uint32_t)_dimensions.width;
        cfg.height = (uint32_t)_dimensions.height;
        cfg.bit_depth = _bitDepth;
        cfg.max_dpb_slots = caps.max_dpb_slots[_rnCodec] ? caps.max_dpb_slots[_rnCodec] : 16u;
        cfg.nal_length_size = _nalLengthSize;
        cfg.decode_order = decodeOrder ? true : false;
        // VP9 carries its uncompressed header in each packet; vpcC is container metadata only.
        if (_rnCodec != RN_VDEC_VP9) {
            cfg.extradata = _extradata.bytes;
            cfg.extradata_size = _extradata.length;
        }
        int rc = rn_vk_video_session_create(_vkCtx, &cfg, &_vkSession);
        if (rc == 0 && _vkSession) {
            _hardwareQueueReady = YES;
        } else {
            _statusReason = [NSString stringWithFormat:@"vkCreateVideoSessionKHR failed (%d)", rc];
        }
    }

    return self;
}

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                                     vkDir:(nullable NSString *)vkDir
                                     error:(NSError * _Nullable * _Nullable)error {
    return [self initCommonWithCodecType:codecType formatDescription:formatDescription vkDir:vkDir
                            sharedDevice:NULL borrowedContext:NULL borrowedCaps:NULL decodeOrder:NO error:error];
}

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                              sharedDevice:(const rn_vk_video_shared_device_t *)sharedDevice
                                     error:(NSError * _Nullable * _Nullable)error {
    return [self initCommonWithCodecType:codecType formatDescription:formatDescription vkDir:nil
                            sharedDevice:sharedDevice borrowedContext:NULL borrowedCaps:NULL decodeOrder:NO error:error];
}

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                           borrowedContext:(rn_vk_video_ctx_t *)borrowedCtx
                                      caps:(const rn_vk_video_caps_t *)borrowedCaps
                               decodeOrder:(BOOL)decodeOrder
                                     error:(NSError * _Nullable * _Nullable)error {
    return [self initCommonWithCodecType:codecType formatDescription:formatDescription vkDir:nil
                            sharedDevice:NULL borrowedContext:borrowedCtx borrowedCaps:borrowedCaps
                             decodeOrder:decodeOrder error:error];
}

- (void)dealloc {
    if (_vkSession) {
        rn_vk_video_session_destroy(_vkSession);
        _vkSession = NULL;
    }
    if (_vkCtx && _ownsVkCtx) {
        rn_vk_video_close(_vkCtx);
    }
    _vkCtx = NULL;
}

- (OSType)targetPixelFormat {
    if (_bitDepth > 8u) {
        return _fullRange ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange
                          : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    }
    return _fullRange ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange
                      : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

- (NSDictionary<NSString *, id> *)recommendedPixelBufferAttributes {
    OSType pixFmt = [self targetPixelFormat];
    int padRows = rn_cv_video_padding_rows((uint32_t)_dimensions.width, _bitDepth);
    return @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(pixFmt),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(_dimensions.width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(_dimensions.height),
        (__bridge NSString *)kCVPixelBufferExtendedPixelsBottomKey: @(padRows),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey: @YES,
    };
}

- (nullable CVPixelBufferRef)createIOSurfaceNV12PixelBufferWithError:(NSError * _Nullable * _Nullable)error {
    CVPixelBufferRef pb = NULL;
    NSDictionary *attrs = [self recommendedPixelBufferAttributes];
    CVReturn cv = CVPixelBufferCreate(kCFAllocatorDefault,
                                      (size_t)_dimensions.width,
                                      (size_t)_dimensions.height,
                                      [self targetPixelFormat],
                                      (__bridge CFDictionaryRef)attrs,
                                      &pb);
    if (cv != kCVReturnSuccess || !pb) {
        if (error) {
            *error = rnVideoMakeError(-19321 /* MEErrorAllocationFailure */,
                                      [NSString stringWithFormat:@"CVPixelBufferCreate failed (%d)", (int)cv]);
        }
        return NULL;
    }
    rnApplyColorAttachments(pb, _colorAttachments);
    return pb;
}

typedef struct {
    CVPixelBufferRef targetPb;
    int gotFrame;
    int xferRc;
} RNSyncDecodeCtx;

static int rnSyncEmitPicture(void *userCtx, void *frameOpaque,
                             rn_vk_video_picture_t *picture,
                             uint32_t width, uint32_t height, uint32_t depth) {
    (void)frameOpaque;
    RNSyncDecodeCtx *ctx = (RNSyncDecodeCtx *)userCtx;
    if (!ctx || !ctx->targetPb) return -EINVAL;
    ctx->gotFrame = 1;
    ctx->xferRc = rn_cv_transfer_picture(picture, ctx->targetPb, width, height, depth);
    return ctx->xferRc;
}

- (BOOL)decodeSampleBuffer:(CMSampleBufferRef)sampleBuffer
           intoPixelBuffer:(CVPixelBufferRef)pixelBuffer
                     error:(NSError * _Nullable * _Nullable)error {
    if (!sampleBuffer || !pixelBuffer) {
        if (error) *error = rnVideoMakeError(-19322 /* MEErrorInvalidParameter */, @"Null sampleBuffer or pixelBuffer");
        return NO;
    }
    if (!_hardwareQueueReady || !_vkSession) {
        if (error) {
            *error = rnVideoMakeError(-19320 /* MEErrorUnsupportedFeature */,
                                      _statusReason ?: @"VCN 4.0 hardware video queue is not active");
        }
        return NO;
    }

    CMBlockBufferRef blockBuf = CMSampleBufferGetDataBuffer(sampleBuffer);
    if (!blockBuf) {
        if (error) *error = rnVideoMakeError(-19327 /* MEErrorNoSamples */, @"CMSampleBuffer has no CMBlockBuffer");
        return NO;
    }
    const size_t totalLen = CMBlockBufferGetDataLength(blockBuf);
    if (totalLen == 0) {
        if (error) *error = rnVideoMakeError(-19327 /* MEErrorNoSamples */, @"Empty video sample buffer");
        return NO;
    }

    NSMutableData *packet = [NSMutableData dataWithLength:totalLen];
    if (!packet || CMBlockBufferCopyDataBytes(blockBuf, 0, totalLen, packet.mutableBytes) != kCMBlockBufferNoErr) {
        if (error) *error = rnVideoMakeError(-19323 /* MEErrorParsingFailure */, @"CMBlockBufferCopyDataBytes failed");
        return NO;
    }

    BOOL isSync = YES;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        CFBooleanRef notSync = dict ? (CFBooleanRef)CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync) : NULL;
        if (notSync && CFBooleanGetValue(notSync)) isSync = NO;
    }

    const int64_t ptsUs = rnCMTimeToUs(CMSampleBufferGetPresentationTimeStamp(sampleBuffer));
    const int64_t dtsUs = rnCMTimeToUs(CMSampleBufferGetDecodeTimeStamp(sampleBuffer));

    RNSyncDecodeCtx syncCtx = { .targetPb = pixelBuffer, .gotFrame = 0, .xferRc = 0 };
    rn_vk_video_set_picture_output(_vkSession, rnSyncEmitPicture, &syncCtx);
    int rc = rn_vk_video_decode_submit_timed(_vkSession, packet.bytes, packet.length,
                                             isSync, ptsUs, dtsUs, NULL, NULL, NULL, NULL);
    rn_vk_video_set_picture_output(_vkSession, NULL, NULL);

    if (rc != 0 || !syncCtx.gotFrame || syncCtx.xferRc != 0) {
        int errCode = rc != 0 ? rc : (syncCtx.xferRc != 0 ? syncCtx.xferRc : -EAGAIN);
        if (error) {
            *error = rnVideoMakeError(-19324 /* MEErrorInternalFailure */,
                                      [NSString stringWithFormat:@"rn_vk_video_decode_submit failed (%d)", errCode]);
        }
        return NO;
    }
    rnApplyColorAttachments(pixelBuffer, _colorAttachments);
    return YES;
}

- (BOOL)canAcceptFormatDescription:(CMFormatDescriptionRef)formatDescription {
    if (!formatDescription) return NO;
    if (CMFormatDescriptionGetMediaSubType(formatDescription) != _codecType) return NO;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(formatDescription);
    return dims.width == _dimensions.width && dims.height == _dimensions.height;
}

@end

#if RN_HAVE_MEDIA_EXTENSION_SDK

static pthread_mutex_t g_me_vk_lock = PTHREAD_MUTEX_INITIALIZER;
static rn_vk_video_ctx_t *g_me_vk_ctx = NULL;
static rn_vk_video_caps_t g_me_vk_caps;

static rn_vk_video_ctx_t *rnMEEnsureSharedContext(rn_vk_video_caps_t *capsOut) {
    pthread_mutex_lock(&g_me_vk_lock);
    if (!g_me_vk_ctx) {
        memset(&g_me_vk_caps, 0, sizeof(g_me_vk_caps));
        g_me_vk_ctx = rn_vk_video_open(NULL, &g_me_vk_caps);
        os_log(rnVideoLog(),
               "MediaExtension VCN open: ctx=%{public}s dev=%{public}s icd=%{public}s codecs=0x%x reason=%{public}s",
               g_me_vk_ctx ? "ok" : "null",
               g_me_vk_caps.device_name,
               g_me_vk_caps.icd_path,
               g_me_vk_caps.codecs_mask,
               g_me_vk_caps.status_reason);
    }
    if (capsOut) *capsOut = g_me_vk_caps;
    rn_vk_video_ctx_t *ctx = g_me_vk_ctx;
    pthread_mutex_unlock(&g_me_vk_lock);
    return ctx;
}

typedef void (^RNMECompletionBlock)(CVImageBufferRef _Nullable, MEDecodeFrameStatus, NSError * _Nullable);

static void rnMEDecoderDecrementPending(RedNaviMEVideoDecoder *decoder);

@interface RNMEFrameReq : NSObject {
@public
    atomic_flag _completed;
    BOOL _doNotOutput;
    RNMECompletionBlock _completion;
    __weak RedNaviMEVideoDecoder *_decoder;
}
- (instancetype)initWithDecoder:(RedNaviMEVideoDecoder *)decoder
                    doNotOutput:(BOOL)doNotOutput
                     completion:(RNMECompletionBlock)completion;
- (void)completeWithImage:(CVImageBufferRef _Nullable)img
                   status:(MEDecodeFrameStatus)status
                    error:(NSError * _Nullable)err;
@end

@implementation RNMEFrameReq

- (instancetype)initWithDecoder:(RedNaviMEVideoDecoder *)decoder
                    doNotOutput:(BOOL)doNotOutput
                     completion:(RNMECompletionBlock)completion {
    self = [super init];
    if (self) {
        atomic_flag_clear(&_completed);
        _doNotOutput = doNotOutput;
        _completion = [completion copy];
        _decoder = decoder;
    }
    return self;
}

- (void)completeWithImage:(CVImageBufferRef _Nullable)img
                   status:(MEDecodeFrameStatus)status
                    error:(NSError * _Nullable)err {
    if (atomic_flag_test_and_set(&_completed)) return;
    RNMECompletionBlock cb = _completion;
    _completion = nil;
    RedNaviMEVideoDecoder *dec = _decoder;
    _decoder = nil;
    if (dec) rnMEDecoderDecrementPending(dec);
    if (cb) cb(img, status, err);
}

- (void)dealloc {
    [self completeWithImage:NULL status:MEDecodeFrameFrameDropped error:nil];
}

@end

static void rnMEFrameRelease(void *opaque) {
    if (opaque) CFRelease(opaque);
}

@interface RedNaviMEVideoDecoder () {
@public
    RedNaviVideoDecoderCore *_core;
    MEVideoDecoderPixelBufferManager *_pbManager;
    dispatch_queue_t _decodeQueue;
    dispatch_queue_t _xferQueue;
    dispatch_group_t _xferGroup;
    dispatch_semaphore_t _xferInFlight;
    atomic_int _pendingFrames;
    atomic_int _invalidated;
}
- (instancetype)initWithCore:(RedNaviVideoDecoderCore *)core
          pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager;
@end

static const int kRNMEMaxPendingFrames = 4;

static void rnMEDecoderDecrementPending(RedNaviMEVideoDecoder *decoder) {
    if (!decoder) return;
    int prev = atomic_fetch_sub(&decoder->_pendingFrames, 1);
    if (prev == kRNMEMaxPendingFrames) {
        [[NSNotificationCenter defaultCenter]
            postNotificationName:MEVideoDecoderReadyForMoreMediaDataDidChangeNotification
                          object:decoder];
    }
}

static int rnMEEmitPicture(void *userCtx, void *frameOpaque,
                           rn_vk_video_picture_t *picture,
                           uint32_t width, uint32_t height, uint32_t depth) {
    RedNaviMEVideoDecoder *dec = (__bridge RedNaviMEVideoDecoder *)userCtx;
    RNMEFrameReq *req = (__bridge RNMEFrameReq *)frameOpaque;
    if (!dec || !req) return 0;

    if (atomic_load(&dec->_invalidated) || req->_doNotOutput) {
        [req completeWithImage:NULL status:MEDecodeFrameFrameDropped error:nil];
        return 0;
    }

    rn_vk_video_picture_t *detached = rn_vk_video_picture_detach(picture);
    if (detached) {
        dispatch_semaphore_wait(dec->_xferInFlight, DISPATCH_TIME_FOREVER);
        dispatch_group_async(dec->_xferGroup, dec->_xferQueue, ^{
            @autoreleasepool {
                if (atomic_load(&dec->_invalidated)) {
                    rn_vk_video_picture_release(detached);
                    dispatch_semaphore_signal(dec->_xferInFlight);
                    [req completeWithImage:NULL status:MEDecodeFrameFrameDropped error:nil];
                    return;
                }
                NSError *pbErr = nil;
                CVPixelBufferRef outPb = dec->_pbManager
                                       ? [dec->_pbManager createPixelBufferAndReturnError:&pbErr]
                                       : [dec->_core createIOSurfaceNV12PixelBufferWithError:&pbErr];
                if (!outPb) {
                    rn_vk_video_picture_release(detached);
                    dispatch_semaphore_signal(dec->_xferInFlight);
                    [req completeWithImage:NULL
                                    status:MEDecodeFrameNoStatus
                                     error:(pbErr ?: rnVideoMakeError(MEErrorAllocationFailure, @"PixelBuffer allocation failed"))];
                    return;
                }
                int trc = rn_cv_transfer_picture(detached, outPb, width, height, depth);
                rn_vk_video_picture_release(detached);
                dispatch_semaphore_signal(dec->_xferInFlight);
                if (trc != 0) {
                    CVPixelBufferRelease(outPb);
                    [req completeWithImage:NULL
                                    status:MEDecodeFrameNoStatus
                                     error:rnVideoMakeError(MEErrorInternalFailure,
                                                            [NSString stringWithFormat:@"rn_cv_transfer_picture failed (%d)", trc])];
                    return;
                }
                rnApplyColorAttachments(outPb, dec->_core.colorAttachments);
                [req completeWithImage:outPb status:MEDecodeFrameNoStatus error:nil];
                CVPixelBufferRelease(outPb);
            }
        });
        return 0;
    }

    NSError *pbErr = nil;
    CVPixelBufferRef outPb = dec->_pbManager
                           ? [dec->_pbManager createPixelBufferAndReturnError:&pbErr]
                           : [dec->_core createIOSurfaceNV12PixelBufferWithError:&pbErr];
    if (!outPb) {
        [req completeWithImage:NULL
                        status:MEDecodeFrameNoStatus
                         error:(pbErr ?: rnVideoMakeError(MEErrorAllocationFailure, @"PixelBuffer allocation failed"))];
        return -ENOMEM;
    }
    int trc = rn_cv_transfer_picture(picture, outPb, width, height, depth);
    if (trc != 0) {
        CVPixelBufferRelease(outPb);
        [req completeWithImage:NULL
                        status:MEDecodeFrameNoStatus
                         error:rnVideoMakeError(MEErrorInternalFailure,
                                                [NSString stringWithFormat:@"rn_cv_transfer_picture failed (%d)", trc])];
        return trc;
    }
    rnApplyColorAttachments(outPb, dec->_core.colorAttachments);
    [req completeWithImage:outPb status:MEDecodeFrameNoStatus error:nil];
    CVPixelBufferRelease(outPb);
    return 0;
}

@implementation RedNaviMEVideoDecoderExtension

- (instancetype)init {
    return [super init];
}

- (id<MEVideoDecoder> _Nullable)videoDecoderWithCodecType:(CMVideoCodecType)codecType
                                   videoFormatDescription:(CMVideoFormatDescriptionRef)videoFormatDescription
                               videoDecoderSpecifications:(NSDictionary<NSString *,id> *)videoDecoderSpecifications
                       extensionDecoderPixelBufferManager:(MEVideoDecoderPixelBufferManager *)extensionDecoderPixelBufferManager
                                                    error:(NSError *__autoreleasing  _Nullable * _Nullable)error {
    (void)videoDecoderSpecifications;
    rn_vk_video_caps_t sharedCaps;
    rn_vk_video_ctx_t *sharedCtx = rnMEEnsureSharedContext(&sharedCaps);
    if (!sharedCtx || !sharedCaps.has_video_queue) {
        NSString *reason = sharedCaps.status_reason[0]
                         ? [NSString stringWithUTF8String:sharedCaps.status_reason]
                         : @"VCN 4.0 hardware video queue unavailable";
        if (error) *error = rnVideoMakeError(MEErrorUnsupportedFeature, reason);
        return nil;
    }

    NSError *initErr = nil;
    RedNaviVideoDecoderCore *core = [[RedNaviVideoDecoderCore alloc] initWithCodecType:codecType
                                                                     formatDescription:videoFormatDescription
                                                                       borrowedContext:sharedCtx
                                                                                  caps:&sharedCaps
                                                                           decodeOrder:YES
                                                                                 error:&initErr];
    if (!core) {
        if (error) *error = initErr;
        return nil;
    }
    if (!core.hardwareQueueReady) {
        os_log(rnVideoLog(), "MediaExtension rejecting codec=0x%08x %dx%d: %{public}s",
               (unsigned)codecType, core.dimensions.width, core.dimensions.height,
               core.statusReason.UTF8String);
        // Return MEErrorUnsupportedFeature so VideoToolbox transparently falls back.
        if (error) *error = rnVideoMakeError(MEErrorUnsupportedFeature, core.statusReason);
        return nil;
    }
    os_log(rnVideoLog(), "MediaExtension created VCN4 session codec=0x%08x %dx%d %u-bit",
           (unsigned)codecType, core.dimensions.width, core.dimensions.height, core.bitDepth);
    if (extensionDecoderPixelBufferManager) {
        extensionDecoderPixelBufferManager.pixelBufferAttributes = [core recommendedPixelBufferAttributes];
    }
    return [[RedNaviMEVideoDecoder alloc] initWithCore:core
                                    pixelBufferManager:extensionDecoderPixelBufferManager];
}

@end

@implementation RedNaviMEVideoDecoder

@synthesize recommendedThreadCount = _recommendedThreadCount;
@synthesize reducedResolution = _reducedResolution;

- (instancetype)initWithCore:(RedNaviVideoDecoderCore *)core
          pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager {
    self = [super init];
    if (self) {
        _core = core;
        _pbManager = pixelBufferManager;
        _recommendedThreadCount = 1;
        dispatch_queue_attr_t qattr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        _decodeQueue = dispatch_queue_create("org.rednavi.me.decode", qattr);
        _xferQueue = dispatch_queue_create("org.rednavi.me.xfer", qattr);
        _xferGroup = dispatch_group_create();
        _xferInFlight = dispatch_semaphore_create(2);
        atomic_init(&_pendingFrames, 0);
        atomic_init(&_invalidated, 0);
        if (_core.vkSession) {
            rn_vk_video_set_picture_output(_core.vkSession, rnMEEmitPicture, (__bridge void *)self);
        }
    }
    return self;
}

- (void)dealloc {
    atomic_store(&_invalidated, 1);
    if (_decodeQueue) {
        dispatch_sync(_decodeQueue, ^{
            if (_core.vkSession) {
                (void)rn_vk_video_decode_flush(_core.vkSession, NULL, NULL);
                rn_vk_video_set_picture_output(_core.vkSession, NULL, NULL);
            }
        });
    }
    if (_xferGroup) {
        dispatch_group_wait(_xferGroup, DISPATCH_TIME_FOREVER);
    }
}

- (BOOL)isReadyForMoreMediaData {
    return atomic_load(&_pendingFrames) < kRNMEMaxPendingFrames;
}

- (BOOL)producesRAWOutput {
    return NO;
}

- (BOOL)contentHasInterframeDependencies {
    return YES;
}

- (NSInteger)actualThreadCount {
    return 1;
}

- (NSArray<NSNumber *> *)supportedPixelFormatsOrderedByQuality {
    return @[
        @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
        @(kCVPixelFormatType_420YpCbCr10BiPlanarFullRange),
        @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
        @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
    ];
}

- (BOOL)canAcceptFormatDescription:(CMFormatDescriptionRef)formatDescription {
    return [_core canAcceptFormatDescription:formatDescription];
}

- (void)decodeFrameFromSampleBuffer:(CMSampleBufferRef)sampleBuffer
                            options:(MEDecodeFrameOptions *)options
                  completionHandler:(void (^)(CVImageBufferRef _Nullable, MEDecodeFrameStatus, NSError * _Nullable))completionHandler {
    if (!sampleBuffer || !completionHandler) {
        if (completionHandler) {
            completionHandler(NULL, MEDecodeFrameNoStatus,
                              rnVideoMakeError(MEErrorInvalidParameter, @"Null sampleBuffer"));
        }
        return;
    }
    if (!_core.hardwareQueueReady || !_core.vkSession || atomic_load(&_invalidated)) {
        completionHandler(NULL, MEDecodeFrameNoStatus,
                          rnVideoMakeError(MEErrorUnsupportedFeature,
                                           _core.statusReason ?: @"VCN 4.0 session inactive"));
        return;
    }

    CMBlockBufferRef blockBuf = CMSampleBufferGetDataBuffer(sampleBuffer);
    const size_t totalLen = blockBuf ? CMBlockBufferGetDataLength(blockBuf) : 0;
    if (!blockBuf || totalLen == 0) {
        completionHandler(NULL, MEDecodeFrameNoStatus,
                          rnVideoMakeError(MEErrorNoSamples, @"Empty video sample buffer"));
        return;
    }

    NSMutableData *packet = [NSMutableData dataWithLength:totalLen];
    if (!packet || CMBlockBufferCopyDataBytes(blockBuf, 0, totalLen, packet.mutableBytes) != kCMBlockBufferNoErr) {
        completionHandler(NULL, MEDecodeFrameNoStatus,
                          rnVideoMakeError(MEErrorParsingFailure, @"CMBlockBufferCopyDataBytes failed"));
        return;
    }

    BOOL isSync = YES;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sampleBuffer, false);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFDictionaryRef dict = (CFDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        CFBooleanRef notSync = dict ? (CFBooleanRef)CFDictionaryGetValue(dict, kCMSampleAttachmentKey_NotSync) : NULL;
        if (notSync && CFBooleanGetValue(notSync)) isSync = NO;
    }

    const int64_t ptsUs = rnCMTimeToUs(CMSampleBufferGetPresentationTimeStamp(sampleBuffer));
    const int64_t dtsUs = rnCMTimeToUs(CMSampleBufferGetDecodeTimeStamp(sampleBuffer));
    const BOOL doNotOutput = options ? options.doNotOutputFrame : NO;

    RNMEFrameReq *req = [[RNMEFrameReq alloc] initWithDecoder:self
                                                  doNotOutput:doNotOutput
                                                   completion:completionHandler];
    if (!req) {
        completionHandler(NULL, MEDecodeFrameNoStatus,
                          rnVideoMakeError(MEErrorAllocationFailure, @"Frame request allocation failed"));
        return;
    }

    int nextPending = atomic_fetch_add(&_pendingFrames, 1) + 1;
    if (nextPending == kRNMEMaxPendingFrames) {
        [[NSNotificationCenter defaultCenter]
            postNotificationName:MEVideoDecoderReadyForMoreMediaDataDidChangeNotification
                          object:self];
    }

    dispatch_async(_decodeQueue, ^{
        @autoreleasepool {
            if (atomic_load(&self->_invalidated)) {
                [req completeWithImage:NULL status:MEDecodeFrameFrameDropped error:nil];
                return;
            }
            void *opaque = (void *)CFBridgingRetain(req);
            int rc = rn_vk_video_decode_submit_timed(self->_core.vkSession,
                                                     packet.bytes, packet.length,
                                                     isSync, ptsUs, dtsUs,
                                                     opaque, rnMEFrameRelease,
                                                     NULL, NULL);
            if (rc != 0) {
                [req completeWithImage:NULL
                                status:MEDecodeFrameNoStatus
                                 error:rnVideoMakeError(MEErrorInternalFailure,
                                                        [NSString stringWithFormat:@"rn_vk_video_decode_submit_timed failed (%d)", rc])];
            }
        }
    });
}

@end

#endif // RN_HAVE_MEDIA_EXTENSION_SDK

OSStatus RedNaviVTDecoderRegister(void) {
#if RN_HAVE_MEDIA_EXTENSION_SDK
    if (@available(macOS 15.0, *)) {
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_AV1);
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_HEVC);
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_H264);
    }
#endif
    return noErr;
}

OSStatus RedNaviVTDecoderProbe(rn_vk_video_caps_t *caps_out, const char * _Nullable vk_dir) {
    if (!caps_out) return paramErr;
    NSString *dir = vk_dir ? [NSString stringWithUTF8String:vk_dir] : nil;
    [RedNaviVideoDecoderCore probeCapabilities:caps_out vkDir:dir];
    return caps_out->icd_loaded ? noErr : kVTCouldNotFindVideoDecoderErr;
}
