// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// macOS MediaExtension (MEVideoDecoderExtension / MEVideoDecoder) and VideoToolbox
// plug-in bridge for RedNavi VCN 4.0 hardware video decode.
#ifndef REDNAVI_VIDEO_DECODER_H
#define REDNAVI_VIDEO_DECODER_H

#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>

#if defined(__has_include) && __has_include(<MediaExtension/MediaExtension.h>)
#import <MediaExtension/MediaExtension.h>
#define RN_HAVE_MEDIA_EXTENSION_SDK 1
#else
#define RN_HAVE_MEDIA_EXTENSION_SDK 0
#endif

#include "rn_vk_video.h"

NS_ASSUME_NONNULL_BEGIN

// Direct Objective-C / C bridge usable from both VideoToolbox plug-in, MediaExtension .appex,
// and standalone test harnesses without requiring an Apple-signed MediaExtension profile.
@interface RedNaviVideoDecoderCore : NSObject
@property (nonatomic, readonly) CMVideoCodecType codecType;
@property (nonatomic, readonly) CMVideoDimensions dimensions;
@property (nonatomic, readonly) uint32_t bitDepth;
@property (nonatomic, readonly) BOOL fullRange;
@property (nonatomic, readonly) BOOL hardwareQueueReady;
@property (nonatomic, readonly, copy) NSString *statusReason;
@property (nonatomic, readonly, copy) NSDictionary<NSString *, id> *colorAttachments;

+ (BOOL)supportsCodecType:(CMVideoCodecType)codecType;
+ (void)probeCapabilities:(rn_vk_video_caps_t *)capsOut vkDir:(nullable NSString *)vkDir;

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                                     vkDir:(nullable NSString *)vkDir
                                     error:(NSError * _Nullable * _Nullable)error;

- (nullable instancetype)initWithCodecType:(CMVideoCodecType)codecType
                         formatDescription:(CMVideoFormatDescriptionRef)formatDescription
                              sharedDevice:(const rn_vk_video_shared_device_t *)sharedDevice
                                     error:(NSError * _Nullable * _Nullable)error;

- (NSDictionary<NSString *, id> *)recommendedPixelBufferAttributes;

- (nullable CVPixelBufferRef)createIOSurfaceNV12PixelBufferWithError:(NSError * _Nullable * _Nullable)error CF_RETURNS_RETAINED;

- (BOOL)decodeSampleBuffer:(CMSampleBufferRef)sampleBuffer
           intoPixelBuffer:(CVPixelBufferRef)pixelBuffer
                     error:(NSError * _Nullable * _Nullable)error;

- (BOOL)canAcceptFormatDescription:(CMFormatDescriptionRef)formatDescription;
@end

#if RN_HAVE_MEDIA_EXTENSION_SDK
API_AVAILABLE(macos(14.0))
@interface RedNaviMEVideoDecoderExtension : NSObject <MEVideoDecoderExtension>
@end

API_AVAILABLE(macos(14.0))
@interface RedNaviMEVideoDecoder : NSObject <MEVideoDecoder>
@end
#endif

#ifdef __cplusplus
extern "C" {
#endif

// VideoToolbox CMClassImplementations plug-in entry point (RedNaviVideoDecoder.bundle).
OSStatus RedNaviVTDecoderRegister(void);
OSStatus RedNaviVTDecoderProbe(rn_vk_video_caps_t *caps_out, const char * _Nullable vk_dir);

#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_END

#endif
