// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// CPU contract only. No Metal device creation, driver loading or submission.
#import "RNTemporalScaler.h"
#import "RNFrameInterpolator.h"
#include <cassert>
#include <cmath>
#include <cstdio>

@interface Fixture : NSObject
@property(nonatomic, strong) id<MTLDevice> device;
@property(nonatomic) MTLPixelFormat pixelFormat;
@property(nonatomic) MTLTextureType textureType;
@property(nonatomic) MTLTextureUsage usage;
@property(nonatomic) MTLStorageMode storageMode;
@property(nonatomic) NSUInteger width, height, sampleCount, mipmapLevelCount;
@end
@implementation Fixture
@end

static id<MTLTexture> texture(id<MTLDevice> device, MTLPixelFormat format, bool output = false) {
    Fixture *t = [Fixture new];
    t.device = device;
    t.pixelFormat = format;
    t.textureType = MTLTextureType2D;
    t.width = output ? 1920 : 1280;
    t.height = output ? 1080 : 720;
    t.sampleCount = t.mipmapLevelCount = 1;
    t.usage = output ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
    t.storageMode = MTLStorageModePrivate;
    return (id)t;
}

#ifdef RN_TEST_FSR_SDK
#include "RNFSR41.hpp"

// Only opaque fixture tokens cross the test API. They are never dereferenced.
static int tokens[10];
static unsigned dispatchCount;
static uint64_t activeID = 41;
static const char *activeName = "FSR 4.1.2";
static ffxReturnCode_t result = FFX_API_RETURN_OK;
static ffxReturnCode_t query(ffxContext *, ffxQueryDescHeader *header) {
    assert(header->type == FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION);
    auto *v = reinterpret_cast<ffxQueryGetProviderVersion *>(header);
    v->versionId = activeID;
    v->versionName = activeName;
    return FFX_API_RETURN_OK;
}

static ffxReturnCode_t dispatch(ffxContext *, const ffxDispatchDescHeader *header) {
    assert(header->type == FFX_API_DISPATCH_DESC_TYPE_UPSCALE && !header->pNext);
    const auto &d = *reinterpret_cast<const ffxDispatchDescUpscale *>(header);
    assert(d.commandList == &tokens[1] && d.renderSize.width == 1280 && d.upscaleSize.height == 1080);
    assert(d.color.resource == &tokens[2] && d.output.resource == &tokens[3]);
    assert(d.depth.description.format == FFX_API_SURFACE_FORMAT_R32_FLOAT);
    assert(d.motionVectors.description.format == FFX_API_SURFACE_FORMAT_R16G16_FLOAT);
    assert(d.reactive.resource == &tokens[6] && !d.exposure.resource && !d.transparencyAndComposition.resource);
    assert(d.output.state == FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    assert(d.jitterOffset.x == .25f && d.jitterOffset.y == -.5f && d.reset);
    assert(d.motionVectorScale.x == 640 && d.motionVectorScale.y == -360);
    assert(d.frameTimeDelta == 16.5f && d.preExposure == 2.f);
    assert(d.cameraNear == 500 && d.cameraFar == .01f && d.cameraFovAngleVertical == 1.2f);
    assert(d.viewSpaceToMetersFactor == .1f);
    ++dispatchCount;
    return result;
}

static void checkSDK(const RNFXFrame &frame) {
    using namespace rn_fsr41;
    auto device = reinterpret_cast<VkDevice>(&tokens[0]);
    auto commands = reinterpret_cast<VkCommandBuffer>(&tokens[1]);
    ContextRequest request(frame, {device, nullptr, nullptr}, 41);
    assert(request.upscale.header.pNext == &request.api.header);
    assert(request.api.header.pNext == &request.backend.header && request.api.version == FFX_UPSCALER_VERSION);
    assert(request.backend.header.pNext == &request.provider.header);
    assert(request.upscale.flags == (FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE |
                                     FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE));
    ffxContext context = &tokens[7];
    __block bool badLayout = false, alias = false;
    Resolve resolve = ^Image(id<MTLTexture> t) {
        const bool output = t == frame.output;
        unsigned idx = output && !alias ? 3 : 2;
        VkFormat format = VK_FORMAT_R16G16B16A16_SFLOAT;
        if (t == frame.depth) { idx = 4; format = VK_FORMAT_D32_SFLOAT; }
        if (t == frame.motion) { idx = 5; format = VK_FORMAT_R16G16_SFLOAT; }
        if (t == frame.reactive) { idx = 6; format = VK_FORMAT_R8_UNORM; }
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.format = format;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.extent = {uint32_t(t.width), uint32_t(t.height), 1};
        info.arrayLayers = info.mipLevels = 1;
        info.usage = output ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
        return {device, reinterpret_cast<VkImage>(&tokens[idx]), info,
                output || badLayout ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    };
    auto send = [&]() { return record(request, &context, query, dispatch, frame, commands, resolve); };
    assert(!record(request, &context, query, nullptr, frame, commands, resolve));
    activeID = 31;
    assert(!send());
    activeID = 41;
    activeName = "FSR 3.1.6";
    assert(!send());
    activeName = "FSR 4.1.2";
    badLayout = true;
    assert(!send());
    badLayout = false;
    alias = true;
    assert(!send() && dispatchCount == 0);
    alias = false;
    assert(send() && dispatchCount == 1);
    result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    activeName = "FSR 4.1.2 *";
    assert(!send() && dispatchCount == 2);
    puts("FSR 4.1.2 SDK descriptors passed (mock dispatch only)");
}
#endif

static void expectRejection(id<MTL4FXTemporalScaler> scaler, id<MTL4CommandBuffer> commands,
                            NSString *name = NSInvalidArgumentException) {
    @try {
        [scaler encodeToCommandBuffer:commands];
        assert(false);
    } @catch (NSException *exception) {
        assert([exception.name isEqual:name]);
    }
}

int main() {
    @autoreleasepool {
        id<MTLDevice> device = (id)[NSObject new];
        Fixture *command = [Fixture new];
        command.device = device;
        id<MTL4CommandBuffer> commands = (id)command;
        MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
        d.colorTextureFormat = d.outputTextureFormat = MTLPixelFormatRGBA16Float;
        d.depthTextureFormat = MTLPixelFormatDepth32Float;
        d.motionTextureFormat = MTLPixelFormatRG16Float;
        d.inputWidth = 1280;
        d.inputHeight = 720;
        d.outputWidth = 1920;
        d.outputHeight = 1080;
        d.reactiveMaskTextureEnabled = YES;
        d.reactiveMaskTextureFormat = MTLPixelFormatR8Unorm;
        __block unsigned calls = 0;
        __block BOOL succeed = YES;
        __block RNFXFrame captured{};
        RNFXRecorder recorder = ^BOOL(id<MTL4CommandBuffer> cmd, const RNFXFrame *frame) {
            assert(cmd == commands);
            captured = *frame;
            ++calls;
            return succeed;
        };
        d.autoExposureEnabled = NO;
        assert(![[RNTemporalScaler alloc] initWithDevice:device descriptor:d recorder:recorder]);
        d.autoExposureEnabled = YES;
        assert(![[RNTemporalScaler alloc] initWithDevice:device descriptor:d recorder:nil]);
        d.inputContentPropertiesEnabled = YES;
        assert(![[RNTemporalScaler alloc] initWithDevice:device descriptor:d recorder:recorder]);
        d.inputContentPropertiesEnabled = NO;
        d.inputWidth = 1129; // 1920x1080 Balanced, truncated like the SDK.
        d.inputHeight = 635;
        assert([[RNTemporalScaler alloc] initWithDevice:device descriptor:d recorder:recorder]);
        d.inputHeight = 631;
        assert(![[RNTemporalScaler alloc] initWithDevice:device descriptor:d recorder:recorder]);
        d.inputWidth = 639;
        d.inputHeight = 359;
        assert(![[RNTemporalScaler alloc] initWithDevice:device descriptor:d recorder:recorder]);
        d.inputWidth = 1280;
        d.inputHeight = 720;
        RNTemporalScaler *adapter = [[RNTemporalScaler alloc] initWithDevice:device descriptor:d recorder:recorder];
        id<MTL4FXTemporalScaler> scaler = adapter;
        assert(scaler && [scaler conformsToProtocol:@protocol(MTL4FXTemporalScaler)]);
        d.inputWidth = 30;
        assert(scaler.inputContentWidth == 1280 && scaler.outputWidth == 1920);
        scaler.colorTexture = texture(device, scaler.colorTextureFormat);
        scaler.depthTexture = texture(device, scaler.depthTextureFormat);
        scaler.motionTexture = texture(device, scaler.motionTextureFormat);
        scaler.outputTexture = texture(device, scaler.outputTextureFormat, true);
        scaler.preExposure = 2;
        scaler.depthReversed = YES;
        scaler.motionVectorScaleX = 640;
        scaler.motionVectorScaleY = -360;
        scaler.jitterOffsetX = .25f;
        scaler.jitterOffsetY = -.5f;
        const RNFXCamera camera = {16.5f, .01f, 500.f, 1.2f, .1f, YES};
        adapter.camera = camera;
        expectRejection(scaler, commands); // Missing reactive mask.
        scaler.reactiveMaskTexture = texture(device, MTLPixelFormatR8Unorm);
        expectRejection(scaler, commands); // Missing timing and projection.
        adapter.camera = camera;
        command.device = (id)[NSObject new];
        expectRejection(scaler, commands);
        command.device = device;
        adapter.camera = camera;
        scaler.preExposure = NAN;
        expectRejection(scaler, commands);
        scaler.preExposure = 2;
        adapter.camera = camera;
        scaler.jitterOffsetX = 1.5f;
        expectRejection(scaler, commands);
        scaler.jitterOffsetX = .25f;
        assert(calls == 0);
        adapter.camera = camera;
        [scaler encodeToCommandBuffer:commands];
        assert(calls == 1 && captured.reset && captured.motionScaleY == -360 && captured.depthReversed);
        assert(captured.reactive == scaler.reactiveMaskTexture && captured.camera.milliseconds == 16.5f);
#ifdef RN_TEST_FSR_SDK
        checkSDK(captured);
#endif
        adapter.camera = camera;
        [scaler encodeToCommandBuffer:commands];
        assert(!captured.reset);
        scaler.depthReversed = NO;
        adapter.camera = camera;
        [scaler encodeToCommandBuffer:commands];
        assert(captured.reset && !captured.depthReversed);
        succeed = NO;
        adapter.camera = camera;
        expectRejection(scaler, commands, NSInternalInconsistencyException);
        succeed = YES;
        adapter.camera = camera;
        [scaler encodeToCommandBuffer:commands];
        assert(captured.reset && calls == 5);
        puts("Metal 4 FX temporal input checks passed (no GPU)");
        MTLFXFrameInterpolatorDescriptor *fd = [MTLFXFrameInterpolatorDescriptor new];
        fd.inputWidth = 1280;
        fd.inputHeight = 720;
        fd.outputWidth = 1920;
        fd.outputHeight = 1080;
        fd.colorTextureFormat = fd.outputTextureFormat = MTLPixelFormatRGBA16Float;
        fd.depthTextureFormat = MTLPixelFormatDepth32Float;
        fd.motionTextureFormat = MTLPixelFormatRG16Float;
        fd.scaler = adapter;
        assert(![[RNFrameInterpolator alloc] initWithDevice:(id)[NSObject new] descriptor:fd recorder:recorder]);
        RNFrameInterpolator *fi = [[RNFrameInterpolator alloc] initWithDevice:device descriptor:fd recorder:recorder];
        assert(fi && [fi conformsToProtocol:@protocol(MTL4FXFrameInterpolator)]);
        fi.depthTexture = scaler.depthTexture;
        fi.motionTexture = scaler.motionTexture;
        fi.colorTexture = texture(device, fd.colorTextureFormat, true);
        ((Fixture *)fi.colorTexture).usage = MTLTextureUsageShaderRead;
        fi.outputTexture = texture(device, fd.outputTextureFormat, true);
        ((Fixture *)fi.outputTexture).usage = fi.outputTextureUsage;
        fi.deltaTime = .016f;
        fi.nearPlane = .1f;
        fi.farPlane = 100;
        fi.fieldOfView = 90;
        [fi encodeToCommandBuffer:commands];
        assert(captured.reset && captured.camera.milliseconds == 16);
        assert(std::fabs(captured.camera.verticalFovRadians - M_PI_2) < .00001);
        fi.prevColorTexture = fi.colorTexture;
        fi.colorTexture = texture(device, fd.colorTextureFormat, true);
        ((Fixture *)fi.colorTexture).usage = MTLTextureUsageShaderRead;
        [fi encodeToCommandBuffer:commands];
        assert(!captured.reset);
        fi.prevColorTexture = nil;
        expectRejection((id)fi, commands);
        fi.shouldResetHistory = YES;
        fi.fieldOfView = NAN;
        expectRejection((id)fi, commands);
        fi.fieldOfView = 60;
        fi.uiTexture = fi.colorTexture;
        expectRejection((id)fi, commands);
        fi.uiTexture = nil;
        [fi encodeToCommandBuffer:commands];
        assert(captured.reset && calls == 8);
        puts("Metal 4 FX interpolation input checks passed (no GPU)");
    }
}
