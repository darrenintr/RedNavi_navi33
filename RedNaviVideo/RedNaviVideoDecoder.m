// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// macOS MediaExtension (MEVideoDecoderExtension / MEVideoDecoder) and VideoToolbox
// plug-in implementation for RedNavi VCN 4.0 hardware video decode.

#import "RedNaviVideoDecoder.h"
#import <IOSurface/IOSurface.h>
#include <errno.h>
#include <string.h>

static NSError *rnVideoMakeError(NSInteger code, NSString *reason) {
#if RN_HAVE_MEDIA_EXTENSION_SDK
    if (@available(macOS 14.0, *)) {
        if (&MediaExtensionErrorDomain != NULL) {
            return [NSError errorWithDomain:MediaExtensionErrorDomain
                                       code:code
                                   userInfo:@{NSLocalizedDescriptionKey: reason ?: @"RedNavi video decode error"}];
        }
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
        case 'vp09':
            if (outCodec) *outCodec = RN_VDEC_VP9;
            return true;
        case kCMVideoCodecType_AV1:
        case 'av01':
            if (outCodec) *outCodec = RN_VDEC_AV1;
            return true;
        default:
            return false;
    }
}

static NSData * _Nullable rnExtractExtradata(CMVideoFormatDescriptionRef fmtDesc, CMVideoCodecType codecType) {
    if (!fmtDesc) return nil;
    NSDictionary *exts = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmtDesc);
    NSDictionary *atoms = exts[(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms];
    if (![atoms isKindOfClass:[NSDictionary class]]) return nil;
    if (codecType == kCMVideoCodecType_H264) return atoms[@"avcC"];
    if (codecType == kCMVideoCodecType_HEVC || codecType == 'hev1') return atoms[@"hvcC"];
    if (codecType == kCMVideoCodecType_VP9  || codecType == 'vp09') return atoms[@"vpcC"];
    if (codecType == kCMVideoCodecType_AV1  || codecType == 'av01') return atoms[@"av1C"];
    return nil;
}

@implementation RedNaviVideoDecoderCore {
    rn_vk_video_ctx_t *_vkCtx;
    rn_vk_video_session_t *_vkSession;
    rn_vk_video_codec_t _rnCodec;
    uint32_t _bitDepth;
    uint8_t _nalLengthSize;
    NSData *_extradata;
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

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                                     vkDir:(nullable NSString *)vkDir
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
    _bitDepth = 8u;
    _nalLengthSize = (_rnCodec == RN_VDEC_H264 || _rnCodec == RN_VDEC_HEVC) ? 4u : 0u;
    _extradata = [rnExtractExtradata(formatDescription, codecType) copy];

    if (_extradata.length > 0 && (_rnCodec == RN_VDEC_H264 || _rnCodec == RN_VDEC_HEVC)) {
        rn_vk_video_extradata_info_t info;
        if (rn_vk_video_parse_extradata(_rnCodec, _extradata.bytes, _extradata.length, NULL, 0, &info) == 0 &&
            info.nal_length_size >= 1 && info.nal_length_size <= 4) {
            _nalLengthSize = info.nal_length_size;
        }
    }

    rn_vk_video_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    _vkCtx = rn_vk_video_open(vkDir.UTF8String, &caps);
    _statusReason = [NSString stringWithUTF8String:caps.status_reason];
    _hardwareQueueReady = NO;

    if (_vkCtx && caps.has_video_queue && (caps.codecs_mask & (1u << _rnCodec))) {
        rn_vk_video_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.codec = _rnCodec;
        cfg.width = (uint32_t)_dimensions.width;
        cfg.height = (uint32_t)_dimensions.height;
        cfg.bit_depth = _bitDepth;
        cfg.max_dpb_slots = 8u;
        cfg.nal_length_size = _nalLengthSize;
        cfg.extradata = _extradata.bytes;
        cfg.extradata_size = _extradata.length;
        int rc = rn_vk_video_session_create(_vkCtx, &cfg, &_vkSession);
        if (rc == 0 && _vkSession) {
            _hardwareQueueReady = YES;
        } else {
            _statusReason = [NSString stringWithFormat:@"vkCreateVideoSessionKHR failed (%d)", rc];
        }
    }

    return self;
}

- (void)dealloc {
    if (_vkSession) {
        rn_vk_video_session_destroy(_vkSession);
        _vkSession = NULL;
    }
    if (_vkCtx) {
        rn_vk_video_close(_vkCtx);
        _vkCtx = NULL;
    }
}

- (NSDictionary<NSString *, id> *)recommendedPixelBufferAttributes {
    OSType pixFmt = (_bitDepth > 8u)
                  ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                  : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    return @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(pixFmt),
        (__bridge NSString *)kCVPixelBufferWidthKey: @(_dimensions.width),
        (__bridge NSString *)kCVPixelBufferHeightKey: @(_dimensions.height),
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
                                      (_bitDepth > 8u)
                                          ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange
                                          : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                      (__bridge CFDictionaryRef)attrs,
                                      &pb);
    if (cv != kCVReturnSuccess || !pb) {
        if (error) {
            *error = rnVideoMakeError(-19321 /* MEErrorAllocationFailure */,
                                      [NSString stringWithFormat:@"CVPixelBufferCreate failed (%d)", (int)cv]);
        }
        return NULL;
    }
    return pb;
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

    CMTime pts = CMSampleBufferGetPresentationTimeStamp(sampleBuffer);
    uint64_t ptsNs = CMTIME_IS_NUMERIC(pts) ? (uint64_t)(CMTimeGetSeconds(pts) * 1e9) : 0ull;

    if (CVPixelBufferLockBaseAddress(pixelBuffer, 0) != kCVReturnSuccess) {
        if (error) *error = rnVideoMakeError(-19324 /* MEErrorInternalFailure */, @"CVPixelBufferLockBaseAddress failed");
        return NO;
    }

    rn_vk_video_frame_out_t frameOut;
    memset(&frameOut, 0, sizeof(frameOut));
    frameOut.width = (uint32_t)CVPixelBufferGetWidth(pixelBuffer);
    frameOut.height = (uint32_t)CVPixelBufferGetHeight(pixelBuffer);
    frameOut.bit_depth = _bitDepth;
    frameOut.y_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 0);
    frameOut.y_stride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 0);
    frameOut.uv_plane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixelBuffer, 1);
    frameOut.uv_stride = CVPixelBufferGetBytesPerRowOfPlane(pixelBuffer, 1);

    int rc = rn_vk_video_decode_frame(_vkSession, packet.bytes, packet.length, isSync, ptsNs, &frameOut);
    CVPixelBufferUnlockBaseAddress(pixelBuffer, 0);

    if (rc != 0) {
        if (error) {
            *error = rnVideoMakeError(-19324 /* MEErrorInternalFailure */,
                                      [NSString stringWithFormat:@"rn_vk_video_decode_frame failed (%d)", rc]);
        }
        return NO;
    }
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

@interface RedNaviMEVideoDecoder ()
- (instancetype)initWithCore:(RedNaviVideoDecoderCore *)core
          pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager;
@end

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
    NSError *initErr = nil;
    RedNaviVideoDecoderCore *core = [[RedNaviVideoDecoderCore alloc] initWithCodecType:codecType
                                                                     formatDescription:videoFormatDescription
                                                                                 vkDir:nil
                                                                                 error:&initErr];
    if (!core) {
        if (error) *error = initErr;
        return nil;
    }
    if (!core.hardwareQueueReady) {
        // Return MEErrorUnsupportedFeature when VCN 4.0 hardware queue is not booted so
        // VideoToolbox transparently falls back to Apple's software decoder instead of failing playback!
        if (error) *error = rnVideoMakeError(MEErrorUnsupportedFeature, core.statusReason);
        return nil;
    }
    if (extensionDecoderPixelBufferManager) {
        extensionDecoderPixelBufferManager.pixelBufferAttributes = [core recommendedPixelBufferAttributes];
    }
    return [[RedNaviMEVideoDecoder alloc] initWithCore:core
                                    pixelBufferManager:extensionDecoderPixelBufferManager];
}

@end

@implementation RedNaviMEVideoDecoder {
    RedNaviVideoDecoderCore *_core;
    MEVideoDecoderPixelBufferManager *_pbManager;
}

@synthesize recommendedThreadCount = _recommendedThreadCount;
@synthesize reducedResolution = _reducedResolution;

- (instancetype)initWithCore:(RedNaviVideoDecoderCore *)core
          pixelBufferManager:(MEVideoDecoderPixelBufferManager *)pixelBufferManager {
    self = [super init];
    if (self) {
        _core = core;
        _pbManager = pixelBufferManager;
        _recommendedThreadCount = 1;
    }
    return self;
}

- (BOOL)isReadyForMoreMediaData {
    return YES;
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
        @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    ];
}

- (BOOL)canAcceptFormatDescription:(CMFormatDescriptionRef)formatDescription {
    return [_core canAcceptFormatDescription:formatDescription];
}

- (void)decodeFrameFromSampleBuffer:(CMSampleBufferRef)sampleBuffer
                            options:(MEDecodeFrameOptions *)options
                  completionHandler:(void (^)(CVImageBufferRef _Nullable, MEDecodeFrameStatus, NSError * _Nullable))completionHandler {
    if (options && options.doNotOutputFrame) {
        // Still feed reference frames to DPB via a temporary IOSurface buffer when needed, then drop output.
        NSError *tmpErr = nil;
        CVPixelBufferRef tmp = [_core createIOSurfaceNV12PixelBufferWithError:&tmpErr];
        if (tmp) {
            [_core decodeSampleBuffer:sampleBuffer intoPixelBuffer:tmp error:&tmpErr];
            CVPixelBufferRelease(tmp);
        }
        completionHandler(NULL, MEDecodeFrameFrameDropped, tmpErr);
        return;
    }

    NSError *pbErr = nil;
    CVPixelBufferRef outPb = _pbManager
                           ? [_pbManager createPixelBufferAndReturnError:&pbErr]
                           : [_core createIOSurfaceNV12PixelBufferWithError:&pbErr];
    if (!outPb) {
        completionHandler(NULL, MEDecodeFrameNoStatus, pbErr);
        return;
    }

    NSError *decErr = nil;
    BOOL ok = [_core decodeSampleBuffer:sampleBuffer intoPixelBuffer:outPb error:&decErr];
    if (!ok) {
        CVPixelBufferRelease(outPb);
        completionHandler(NULL, MEDecodeFrameNoStatus, decErr);
        return;
    }

    completionHandler(outPb, MEDecodeFrameNoStatus, nil);
    CVPixelBufferRelease(outPb);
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
