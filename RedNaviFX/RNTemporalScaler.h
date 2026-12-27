// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#pragma once
#import <MetalFX/MetalFX.h>

// Explicit renderers supply projection and timing. Only the optional app-specific
// MetalFX factory in RNFXRouting enables the default camera and frame clock.
NS_ASSUME_NONNULL_BEGIN

typedef struct {
    float milliseconds;
    float nearDistance, farDistance; // Physical distances, including for reversed Z.
    float verticalFovRadians, metersPerUnit;
    BOOL linearHDR;
} RNFXCamera;

// The recorder owns barriers (RedNavi textures can be untracked) and must retain
// a copy of the frame and its resources through GPU completion.
// Returning NO rejects the frame. Never report success without recording output.
typedef struct {
    id<MTLTexture> color, depth, motion, output;
    id<MTLTexture> _Nullable reactive;
    float jitterX, jitterY;
    float motionScaleX, motionScaleY;
    float preExposure;
    BOOL depthReversed, reset;
    RNFXCamera camera;
} RNFXFrame;

typedef BOOL (^RNFXRecorder)(id<MTL4CommandBuffer> commands, const RNFXFrame *frame);

API_AVAILABLE(macos(26.0))
@interface RNTemporalScaler : NSObject <MTL4FXTemporalScaler>
- (instancetype)init NS_UNAVAILABLE;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device
                             descriptor:(MTLFXTemporalScalerDescriptor *)descriptor
                               recorder:(nullable RNFXRecorder)recorder NS_DESIGNATED_INITIALIZER;

// Supply before every encode. This prototype accepts fixed-size, linear,
// jittered color and depth with unjittered render-pixel motion vectors.
@property(nonatomic) RNFXCamera camera;
@end

NS_ASSUME_NONNULL_END
