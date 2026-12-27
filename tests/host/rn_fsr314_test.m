// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// In-tree command path, real AMD passes, synthetic scene, CPU ICD only.
#import "../../RedNaviMTL/compute.m"
#include "metal_swiftshader_guard.h"
#include <assert.h>

int rn_diag;
@interface RNFSRHostDevice : NSObject
@end
@implementation RNFSRHostDevice
@end

void rn_log(const char *format, ...) {
    if (!getenv("RN_FSR_TEST_LOG")) return;
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

enum { W = 1280, H = 720, OW = 1920, OH = 1080 };

static id<MTLTexture> makeTexture(id<MTLDevice> device, MTLPixelFormat format, BOOL output) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:output ? OW : W height:output ? OH : H mipmapped:NO];
    d.storageMode = output ? MTLStorageModePrivate : MTLStorageModeShared;
    d.usage = output ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
    id<MTLTexture> texture = RNFXTexture(device, d);
    assert(texture);
    return texture;
}

static NSData *runFrame(RNMetal4Queue *queue, RNTemporalScaler *scaler, int frame, BOOL reset, BOOL hdr) {
    id<MTLDevice> device = queue.device;
    static __fp16 color[H][W][4], motion[H][W][2];
    static float depth[H][W];
    static uint8_t reactive[H][W];
    const float jitterX = (frame % 2 ? -0.25f : 0.25f);
    const float jitterY = (frame % 2 ? 0.33f : -0.33f);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
        const float position = x + jitterX - frame;
        const BOOL right = position >= W / 2;
        const float fine = fmodf(position + 0.35f * (y + jitterY) + 10, 5) < 2.5f ? 0.2f : 0;
        color[y][x][0] = (right ? 0.1f : 0.7f) + fine;
        color[y][x][1] = 0.15f + fine;
        color[y][x][2] = (right ? 0.7f : 0.1f) + fine;
        color[y][x][3] = 1;
        motion[y][x][0] = frame ? -1 : 0;
        motion[y][x][1] = 0;
        depth[y][x] = (right ^ scaler.depthReversed) ? 0.75f : 0.25f;
        reactive[y][x] = y < 8 ? 200 : 0;
    }
    const MTLRegion region = MTLRegionMake2D(0, 0, W, H);
    [scaler.colorTexture replaceRegion:region mipmapLevel:0 withBytes:color bytesPerRow:sizeof(color[0])];
    [scaler.motionTexture replaceRegion:region mipmapLevel:0 withBytes:motion bytesPerRow:sizeof(motion[0])];
    [scaler.depthTexture replaceRegion:region mipmapLevel:0 withBytes:depth bytesPerRow:sizeof(depth[0])];
    [scaler.reactiveMaskTexture replaceRegion:region mipmapLevel:0 withBytes:reactive bytesPerRow:sizeof(reactive[0])];
    scaler.jitterOffsetX = jitterX;
    scaler.jitterOffsetY = jitterY;
    scaler.reset = reset;
    scaler.camera = (RNFXCamera){16.67f, .1f, 500.f, 1.2f, 1.f, hdr};

    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    [commands beginCommandBufferWithAllocator:allocator];
    [scaler encodeToCommandBuffer:commands];
    const NSUInteger row = OW * 8;
    id<MTLBuffer> pixels = (id)[[RedNaviMTLBuffer alloc] initWithDevice:device length:row * OH
                                                               options:MTLResourceStorageModeShared];
    assert(pixels && pixels.contents);
    memset(pixels.contents, 0xff, row * OH);
    id<MTL4ComputeCommandEncoder> copy = [commands computeCommandEncoder];
    [copy copyFromTexture:scaler.outputTexture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
              sourceSize:MTLSizeMake(OW, OH, 1) toBuffer:pixels destinationOffset:0
              destinationBytesPerRow:row destinationBytesPerImage:row * OH];
    [copy endEncoding];
    [commands endCommandBuffer];
    id<MTLCommandBuffer> backing = (id)commands->recording->commands;
    id<MTLSharedEvent> done = (id)[[RedNaviMTLSharedEvent alloc] initLocalWithDevice:device];
    id<MTL4CommandBuffer> batch[] = {commands};
    [queue commit:batch count:1];
    [queue signalEvent:done value:1];
    if (![done waitUntilSignaledValue:1 timeoutMS:60000] || backing.status != MTLCommandBufferStatusCompleted)
        [NSException raise:NSInternalInconsistencyException format:@"FSR submission failed or timed out %@", backing.error];
    const __fp16 *out = pixels.contents;
    double left = 0, right = 0;
    for (int i = 0; i < OW * OH; ++i) {
        const __fp16 *p = out + 4*i;
        for (int c = 0; c < 3; ++c) assert(isfinite((float)p[c]));
        if (i % OW < OW/3) left += (float)p[0] - (float)p[2];
        if (i % OW >= OW*2/3) right += (float)p[2] - (float)p[0];
    }
    printf("frame %d reset %d reverse %d HDR %d, red/blue separation %.4f %.4f\n",
           frame, reset, scaler.depthReversed, hdr, left/(OW*OH/3), right/(OW*OH/3));
    assert(left > 0.3 * OW*OH/3 && right > 0.3 * OW*OH/3);
    return [NSData dataWithBytes:out length:row * OH];
}

static void testInterpolation(RNMetal4Queue *queue) {
    enum { X = 512, Y = 256 };
    id<MTLDevice> device = queue.device;
    MTLFXFrameInterpolatorDescriptor *d = [MTLFXFrameInterpolatorDescriptor new];
    d.inputWidth = d.outputWidth = X;
    d.inputHeight = d.outputHeight = Y;
    d.colorTextureFormat = d.outputTextureFormat = MTLPixelFormatRGBA16Float;
    d.depthTextureFormat = MTLPixelFormatDepth32Float;
    d.motionTextureFormat = MTLPixelFormatRG16Float;
    RNFrameInterpolator *fi = (id)[d newFrameInterpolatorWithDevice:device];
    assert(fi);
    id<MTLTexture> (^texture)(MTLPixelFormat, BOOL) = ^id<MTLTexture>(MTLPixelFormat fmt, BOOL out) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:X height:Y mipmapped:NO];
        desc.storageMode = out ? MTLStorageModePrivate : MTLStorageModeShared;
        desc.usage = out ? fi.outputTextureUsage : MTLTextureUsageShaderRead;
        return RNFXTexture(device, desc);
    };
    fi.motionTexture = texture(d.motionTextureFormat, NO);
    fi.depthTexture = texture(d.depthTextureFormat, NO);
    fi.outputTexture = texture(d.outputTextureFormat, YES);
    fi.nearPlane = .1f;
    fi.farPlane = 1000;
    fi.fieldOfView = 60;
    fi.deltaTime = 1.f / 60;
    static __fp16 color[Y][X][4], motion[Y][X][2];
    static float depth[Y][X];
    const MTLRegion region = MTLRegionMake2D(0, 0, X, Y);
    for (int frame = 0; frame < 14; ++frame) @autoreleasepool {
        fi.prevColorTexture = fi.colorTexture;
        fi.colorTexture = texture(d.colorTextureFormat, NO);
        fi.shouldResetHistory = frame == 0 || frame == 13;
        int edge = frame == 13 ? 160 : 224 + frame * 8;
        for (int y = 0; y < Y; ++y) for (int x = 0; x < X; ++x) {
            color[y][x][0] = x < edge ? .85f : .08f;
            color[y][x][1] = .15f + ((x - edge + y + 512) % 15) * .012f;
            color[y][x][2] = x < edge ? .08f : .85f;
            color[y][x][3] = 1;
            motion[y][x][0] = -8;
            depth[y][x] = .5f;
        }
        [fi.colorTexture replaceRegion:region mipmapLevel:0 withBytes:color bytesPerRow:sizeof(color[0])];
        [fi.motionTexture replaceRegion:region mipmapLevel:0 withBytes:motion bytesPerRow:sizeof(motion[0])];
        [fi.depthTexture replaceRegion:region mipmapLevel:0 withBytes:depth bytesPerRow:sizeof(depth[0])];
        RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
        RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
        [commands beginCommandBufferWithAllocator:allocator];
        [fi encodeToCommandBuffer:commands];
        id<MTLBuffer> pixels = RNFXBuffer(device, sizeof(color));
        memset(pixels.contents, 0xff, sizeof(color));
        id<MTL4ComputeCommandEncoder> copy = [commands computeCommandEncoder];
        [copy copyFromTexture:fi.outputTexture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(X, Y, 1) toBuffer:pixels destinationOffset:0
                  destinationBytesPerRow:sizeof(color[0]) destinationBytesPerImage:sizeof(color)];
        [copy endEncoding];
        [commands endCommandBuffer];
        id<MTLCommandBuffer> backing = (id)commands->recording->commands;
        id<MTLSharedEvent> done = (id)[[RedNaviMTLSharedEvent alloc] initLocalWithDevice:device];
        id<MTL4CommandBuffer> batch[] = {commands};
        [queue commit:batch count:1];
        [queue signalEvent:done value:1];
        if (![done waitUntilSignaledValue:1 timeoutMS:60000] || backing.status != MTLCommandBufferStatusCompleted)
            [NSException raise:NSInternalInconsistencyException format:@"FI submission failed %@", backing.error];
        const __fp16 *p = pixels.contents;
        unsigned red = 0;
        for (int i = 0; i < X * Y; ++i) {
            for (unsigned c = 0; c < 3; ++c) assert(isfinite((float)p[4*i+c]));
            red += p[4*i] > p[4*i+2];
        }
        printf("FI frame %d reset %d rendered edge %d generated edge %.3f\n", frame, fi.shouldResetHistory, edge, (double)red/Y);
        if (fi.shouldResetHistory) assert(fabs((double)red/Y - edge) < 1);
        if (frame >= 5 && frame < 13) assert(fabs((double)red/Y - (edge-4)) < 1.5);
    }
}

int main(void) {
    @autoreleasepool {
        setlinebuf(stdout);
        if (!rn_test_swiftshader_dir(getenv("RN_VK_DIR"))) return 2;
        rn_vk *vk = rn_vk_shared();
        if (!vk || !strstr(rn_vk_device_name(vk), "SwiftShader")) return 2;
        printf("FSR 3.1.4, %s, %dx%d -> %dx%d\n", rn_vk_device_name(vk), W, H, OW, OH);
        // Device identity only. No system plug-in load or Navi 33 admission override.
        unsetenv("RN_METALFX_FSR314");
        unsetenv("RN_METALFX_EXECUTABLE");
        rn_mtl4_install([RNFSRHostDevice class]);
        id<RNFSR314Device> device = (id)[RNFSRHostDevice new];
        RNMetal4Queue *queue = [[RNMetal4Queue alloc] initWithDevice:device label:nil feedbackQueue:nil];
        // Simulate the process selection only in this guarded test. The MetalFX
        // descriptors below are Apple's own classes, with no custom factory calls.
        assert(RNFXInstallRoutes(RNFSRHostDevice.class, RNFXStandard | RNFXMetal4 | RNFXInterpolation,
            ^BOOL(id<MTLDevice> candidate) { return candidate == device; }));
        assert([MTLFXTemporalScalerDescriptor supportsDevice:device]);
        assert([MTLFXTemporalScalerDescriptor supportsMetal4FX:device]);
        assert([MTLFXFrameInterpolatorDescriptor supportsMetal4FX:device]);
        assert([MTLFXFrameInterpolatorDescriptor supportsDevice:device]);
        testInterpolation(queue);
        MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
        d.colorTextureFormat = d.outputTextureFormat = MTLPixelFormatRGBA16Float;
        d.depthTextureFormat = MTLPixelFormatDepth32Float;
        d.motionTextureFormat = MTLPixelFormatRG16Float;
        d.autoExposureEnabled = YES;
        d.outputWidth = OW;
        d.outputHeight = OH;
        d.inputWidth = W;
        d.inputHeight = H;
        // The public entry must refuse this CPU ICD. Exercise its recorder
        // directly below on the exact same implementation under the test guard.
        assert([device respondsToSelector:@selector(rn_fsr314TemporalScalerWithDescriptor:)]);
        assert(![device rn_fsr314TemporalScalerWithDescriptor:d]);
        d.inputHeight = 36;
        d.inputWidth = 64;
        assert(!RNFXCreate314(device, d));
        d.inputWidth = W;
        d.inputHeight = H;
        id<MTL4Compiler> compiler = nil; // embedded pipelines, no runtime compilation
        RNTemporalScaler *scaler = (id)[d newTemporalScalerWithDevice:device compiler:compiler];
        assert(scaler);
        scaler.colorTexture = makeTexture(device, d.colorTextureFormat, NO);
        scaler.motionTexture = makeTexture(device, d.motionTextureFormat, NO);
        scaler.depthTexture = makeTexture(device, d.depthTextureFormat, NO);
        scaler.outputTexture = makeTexture(device, d.outputTextureFormat, YES);
        runFrame(queue, scaler, 0, YES, NO);
        runFrame(queue, scaler, 1, NO, NO);
        NSData *history = runFrame(queue, scaler, 2, NO, NO);
        NSData *cut = runFrame(queue, scaler, 2, YES, NO);
        const __fp16 *a = history.bytes, *b = cut.bytes;
        unsigned changed = 0;
        for (unsigned i = 0; i < OW * OH; ++i)
            if (fabsf((float)a[4*i+1] - (float)b[4*i+1]) > 0.001f) ++changed;
        printf("With identical inputs, reset changed green by >0.001 at %u/%u pixels\n", changed, OW*OH);
        assert(changed > OW * OH / 100);
        scaler.depthReversed = YES;
        runFrame(queue, scaler, 3, NO, NO);
        d.reactiveMaskTextureEnabled = YES;
        d.reactiveMaskTextureFormat = MTLPixelFormatR8Unorm;
        RNTemporalScaler *masked = RNFXCreate314(device, d);
        masked.reactiveMaskTexture = makeTexture(device, d.reactiveMaskTextureFormat, NO);
        masked.colorTexture = scaler.colorTexture;
        masked.motionTexture = scaler.motionTexture;
        masked.depthTexture = scaler.depthTexture;
        masked.outputTexture = scaler.outputTexture;
        runFrame(queue, masked, 4, NO, YES);
        masked.depthReversed = YES;
        runFrame(queue, masked, 5, NO, YES);
        puts("FSR 3.1.4 in-tree Metal 4 SwiftShader pixel checks passed (CPU only)");
    }
}
