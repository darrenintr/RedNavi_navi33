// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

#import "RNTemporalScaler.h"
#include <math.h>

static BOOL validTexture(id<MTLTexture> texture, id<MTLDevice> device, MTLPixelFormat format,
                         NSUInteger width, NSUInteger height, MTLTextureUsage usage) {
    return texture && texture.device == device && texture.textureType == MTLTextureType2D &&
        texture.pixelFormat == format && texture.width == width && texture.height == height &&
        texture.sampleCount == 1 && texture.mipmapLevelCount == 1 && (texture.usage & usage) == usage &&
        texture.storageMode != MTLStorageModeMemoryless;
}

@implementation RNTemporalScaler {
    id<MTLDevice> _device;
    RNFXRecorder _recorder;
    BOOL _hasHistory, _lastReversed, _lastHDR;
    BOOL _automaticCamera;
    double _previousEncode;
}
@synthesize colorTexture, depthTexture, motionTexture, outputTexture, reactiveMaskTexture, exposureTexture, fence;
@synthesize inputWidth, inputHeight, outputWidth, outputHeight, inputContentWidth, inputContentHeight;
@synthesize colorTextureFormat, depthTextureFormat, motionTextureFormat, outputTextureFormat, reactiveMaskTextureFormat;
@synthesize motionVectorScaleX, motionVectorScaleY, jitterOffsetX, jitterOffsetY, preExposure, depthReversed, reset;

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXTemporalScalerDescriptor *)d
                       recorder:(RNFXRecorder)recorder {
    if (!device || !recorder || !d.autoExposureEnabled || d.inputContentPropertiesEnabled ||
        !d.inputWidth || !d.inputHeight || d.inputWidth > d.outputWidth || d.inputHeight > d.outputHeight ||
        d.outputWidth > 16384 || d.outputHeight > 16384 ||
        // FSR truncates each scaled dimension separately. The two intervals
        // [input/output, (input+1)/output) must share a scale from 1/3 to 1.
        d.inputWidth * d.outputHeight >= (d.inputHeight + 1) * d.outputWidth ||
        d.inputHeight * d.outputWidth >= (d.inputWidth + 1) * d.outputHeight ||
        d.inputWidth < d.outputWidth / 3 || d.inputHeight < d.outputHeight / 3 ||
        d.colorTextureFormat != MTLPixelFormatRGBA16Float || d.outputTextureFormat != MTLPixelFormatRGBA16Float ||
        d.depthTextureFormat != MTLPixelFormatDepth32Float || d.motionTextureFormat != MTLPixelFormatRG16Float ||
        (d.reactiveMaskTextureEnabled && d.reactiveMaskTextureFormat != MTLPixelFormatR8Unorm)) return nil;
    if ((self = [super init])) {
        _device = device;
        _recorder = [recorder copy];
        inputWidth = inputContentWidth = d.inputWidth;
        inputHeight = inputContentHeight = d.inputHeight;
        outputWidth = d.outputWidth;
        outputHeight = d.outputHeight;
        colorTextureFormat = d.colorTextureFormat;
        depthTextureFormat = d.depthTextureFormat;
        motionTextureFormat = d.motionTextureFormat;
        outputTextureFormat = d.outputTextureFormat;
        reactiveMaskTextureFormat = d.reactiveMaskTextureEnabled ? d.reactiveMaskTextureFormat : MTLPixelFormatInvalid;
        motionVectorScaleX = motionVectorScaleY = preExposure = 1;
    }
    return self;
}

- (MTLTextureUsage)colorTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)depthTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)motionTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)reactiveTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)outputTextureUsage { return MTLTextureUsageShaderWrite; }
- (BOOL)rnUsesDevice:(id<MTLDevice>)device { return _device == device; }
- (void)rnEnableAutomaticCamera { _automaticCamera = YES; }
- (float)inputContentMinScale { return (float)inputWidth / outputWidth; }
- (float)inputContentMaxScale { return self.inputContentMinScale; }

- (void)encodeToCommandBuffer:(id<MTL4CommandBuffer>)commands {
    RNFXCamera c = _camera;
    _camera = (RNFXCamera){0};
    if (_automaticCamera) {
        const double now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1.e-6;
        double elapsed = _previousEncode ? now - _previousEncode : 1000./60;
        _previousEncode = now;
        // MetalFX's temporal API has no projection or frame timing. Only the
        // opt-in automatic factory uses defaults. Explicit callers stay strict.
        if (!c.milliseconds) {
            if (elapsed > 250) _hasHistory = NO;
            c = (RNFXCamera){fmin(250., fmax(.1, elapsed)), .1f, 1000, (float)M_PI/3, 1, NO};
        }
    }
    const BOOL discard = !_hasHistory || reset || _lastReversed != depthReversed || _lastHDR != c.linearHDR;
    _hasHistory = NO;
    if (commands.device != _device || fence || inputContentWidth != inputWidth || inputContentHeight != inputHeight ||
        !validTexture(colorTexture, _device, colorTextureFormat, inputWidth, inputHeight, self.colorTextureUsage) ||
        !validTexture(depthTexture, _device, depthTextureFormat, inputWidth, inputHeight, self.depthTextureUsage) ||
        !validTexture(motionTexture, _device, motionTextureFormat, inputWidth, inputHeight, self.motionTextureUsage) ||
        !validTexture(outputTexture, _device, outputTextureFormat, outputWidth, outputHeight, self.outputTextureUsage) ||
        outputTexture.storageMode != MTLStorageModePrivate || outputTexture == colorTexture ||
        (reactiveMaskTextureFormat == MTLPixelFormatInvalid ? reactiveMaskTexture != nil :
         !validTexture(reactiveMaskTexture, _device, reactiveMaskTextureFormat, inputWidth, inputHeight, self.reactiveTextureUsage))) {
        [NSException raise:NSInvalidArgumentException format:@"Incompatible Metal 4 commands, textures or synchronization"];
    }
    if (!isfinite(c.milliseconds) || c.milliseconds <= 0 || !isfinite(c.nearDistance) || c.nearDistance <= 0 ||
        !isfinite(c.farDistance) || c.farDistance <= c.nearDistance || !isfinite(c.metersPerUnit) || c.metersPerUnit <= 0 ||
        !isfinite(c.verticalFovRadians) || c.verticalFovRadians <= 0 || c.verticalFovRadians >= M_PI ||
        !isfinite(jitterOffsetX) || !isfinite(jitterOffsetY) || fabsf(jitterOffsetX) > 1 || fabsf(jitterOffsetY) > 1 ||
        !isfinite(preExposure) || preExposure <= 0 ||
        !isfinite(motionVectorScaleX) || !isfinite(motionVectorScaleY) || !motionVectorScaleX || !motionVectorScaleY) {
        [NSException raise:NSInvalidArgumentException format:@"Invalid or missing projection, timing, exposure or motion data"];
    }
    // Auto-exposure ignores the MetalFX R16F exposure texture. It cannot alias FSR's R32F input.
    const RNFXFrame frame = {colorTexture, depthTexture, motionTexture, outputTexture, reactiveMaskTexture,
        jitterOffsetX, jitterOffsetY, motionVectorScaleX, motionVectorScaleY, preExposure, depthReversed, discard, c};
    if (!_recorder(commands, &frame))
        [NSException raise:NSInternalInconsistencyException format:@"Temporal recorder failed, discard the command buffer"];
    _lastReversed = frame.depthReversed;
    _lastHDR = c.linearHDR;
    _hasHistory = YES;
}
@end

#import "RNFrameInterpolator.h"

@implementation RNFrameInterpolator {
    id<MTLDevice> _device;
    RNFXRecorder _recorder;
    BOOL _hasHistory, _lastReversed;
}
@synthesize colorTexture, depthTexture, motionTexture, prevColorTexture, outputTexture, uiTexture, fence;
@synthesize inputWidth, inputHeight, outputWidth, outputHeight;
@synthesize colorTextureFormat, depthTextureFormat, motionTextureFormat, outputTextureFormat, uiTextureFormat;
@synthesize motionVectorScaleX, motionVectorScaleY, jitterOffsetX, jitterOffsetY, depthReversed, shouldResetHistory;
@synthesize nearPlane, farPlane, deltaTime, fieldOfView, aspectRatio, uiTextureComposited;

- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLFXFrameInterpolatorDescriptor *)d
                       recorder:(RNFXRecorder)recorder {
    if (!device || !recorder || d.inputWidth < 64 || d.inputHeight < 64 ||
        d.inputWidth > d.outputWidth || d.inputHeight > d.outputHeight ||
        d.outputWidth > 16384 || d.outputHeight > 16384 ||
        d.colorTextureFormat != MTLPixelFormatRGBA16Float || d.outputTextureFormat != MTLPixelFormatRGBA16Float ||
        d.depthTextureFormat != MTLPixelFormatDepth32Float || d.motionTextureFormat != MTLPixelFormatRG16Float ||
        d.uiTextureFormat != MTLPixelFormatInvalid) return nil;
    if (d.scaler) {
        if (![d.scaler isKindOfClass:RNTemporalScaler.class]) return nil;
        RNTemporalScaler *s = (id)d.scaler;
        if (s.inputWidth != d.inputWidth || s.inputHeight != d.inputHeight ||
            s.outputWidth != d.outputWidth || s.outputHeight != d.outputHeight ||
            s.outputTextureFormat != d.colorTextureFormat || ![s rnUsesDevice:device]) return nil;
    }
    if ((self = [super init])) {
        _device = device;
        _recorder = [recorder copy];
        inputWidth = d.inputWidth;
        inputHeight = d.inputHeight;
        outputWidth = d.outputWidth;
        outputHeight = d.outputHeight;
        colorTextureFormat = d.colorTextureFormat;
        depthTextureFormat = d.depthTextureFormat;
        motionTextureFormat = d.motionTextureFormat;
        outputTextureFormat = d.outputTextureFormat;
        aspectRatio = (float)outputWidth / outputHeight;
        motionVectorScaleX = motionVectorScaleY = 1;
    }
    return self;
}

- (MTLTextureUsage)colorTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)depthTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)motionTextureUsage { return MTLTextureUsageShaderRead; }
- (MTLTextureUsage)uiTextureUsage { return MTLTextureUsageUnknown; }
// The inpainting pyramid consumes the first interpolation pass's result.
- (MTLTextureUsage)outputTextureUsage { return MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead; }

- (void)encodeToCommandBuffer:(id<MTL4CommandBuffer>)commands {
    BOOL discard = !_hasHistory || shouldResetHistory || _lastReversed != depthReversed;
    _hasHistory = NO;
    // The SDK keeps a private copy of the previous color. The MetalFX caller
    // must still supply that frame, allowing use with either implementation.
    if (commands.device != _device || fence || uiTexture || uiTextureComposited ||
        !validTexture(colorTexture, _device, colorTextureFormat, outputWidth, outputHeight, self.colorTextureUsage) ||
        (!discard && !validTexture(prevColorTexture, _device, colorTextureFormat, outputWidth, outputHeight, self.colorTextureUsage)) ||
        !validTexture(depthTexture, _device, depthTextureFormat, inputWidth, inputHeight, self.depthTextureUsage) ||
        !validTexture(motionTexture, _device, motionTextureFormat, inputWidth, inputHeight, self.motionTextureUsage) ||
        !validTexture(outputTexture, _device, outputTextureFormat, outputWidth, outputHeight, self.outputTextureUsage) ||
        outputTexture.storageMode != MTLStorageModePrivate || outputTexture == colorTexture || outputTexture == prevColorTexture ||
        !isfinite(deltaTime) || deltaTime <= 0 || !isfinite(deltaTime * 1000.f) ||
        !isfinite(nearPlane) || nearPlane <= 0 || !isfinite(farPlane) || farPlane <= nearPlane ||
        !isfinite(fieldOfView) || fieldOfView <= 0 || fieldOfView >= 180 ||
        !isfinite(aspectRatio) || fabsf(aspectRatio - (float)inputWidth/inputHeight) > 2.f/inputHeight ||
        !isfinite(jitterOffsetX) || !isfinite(jitterOffsetY) || fabsf(jitterOffsetX) > 1 || fabsf(jitterOffsetY) > 1 ||
        !isfinite(motionVectorScaleX) || !isfinite(motionVectorScaleY) || !motionVectorScaleX || !motionVectorScaleY)
        [NSException raise:NSInvalidArgumentException format:@"Invalid MetalFX interpolation textures, camera or timing"];
    RNFXCamera camera = {deltaTime * 1000.f, nearPlane, farPlane, fieldOfView * (float)(M_PI / 180), 1, YES};
    const RNFXFrame frame = {colorTexture, depthTexture, motionTexture, outputTexture, nil,
        jitterOffsetX, jitterOffsetY, motionVectorScaleX, motionVectorScaleY, 1, depthReversed, discard, camera};
    if (!_recorder(commands, &frame))
        [NSException raise:NSInternalInconsistencyException format:@"Interpolation failed, discard this command buffer"];
    _lastReversed = depthReversed;
    _hasHistory = YES;
}
@end
