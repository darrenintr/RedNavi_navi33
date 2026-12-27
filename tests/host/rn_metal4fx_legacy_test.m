// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// In-tree RedNaviMTL only. The desktop rn-m2v plug-in has a separate command stream.
#import "../../RedNaviMTL/compute.m"
#import "RNTemporalScaler.h"
#include <assert.h>

int rn_diag;
void rn_log(const char *format, ...) { (void)format; }

// Metadata-only textures, no backing images. Check capture by RedNavi's real
// command encoder with a four-slot test pipeline. Nothing is submitted.
static id<MTLTexture> fxTexture(id<MTLDevice> device, MTLPixelFormat format, BOOL output) {
    RedNaviMTLTexture *t = [RedNaviMTLTexture new];
    t->dev = device;
    t->ttype = MTLTextureType2D;
    t->levels = t->samples = t->d = 1;
    t->pf = format;
    t->w = output ? 1920 : 1280;
    t->h = output ? 1080 : 720;
    t->storageMode_ = MTLStorageModePrivate;
    t->usage_ = output ? MTLTextureUsageShaderWrite : MTLTextureUsageShaderRead;
    return (id)t;
}

static void test_metal4_temporal_recording(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
    d.inputWidth = 1280;
    d.inputHeight = 720;
    d.outputWidth = 1920;
    d.outputHeight = 1080;
    d.autoExposureEnabled = YES;
    d.colorTextureFormat = d.outputTextureFormat = MTLPixelFormatRGBA16Float;
    d.depthTextureFormat = MTLPixelFormatDepth32Float;
    d.motionTextureFormat = MTLPixelFormatRG16Float;
    RNTemporalScaler *scaler = [[RNTemporalScaler alloc] initWithDevice:device descriptor:d
        recorder:^BOOL(id<MTL4CommandBuffer> cb, const RNFXFrame *frame) {
            RNMetal4ArgumentTable *table = [[RNMetal4ArgumentTable alloc] initWithDevice:device
                bufferCount:0 textureCount:4 samplerCount:0 maxAttributeStride:0 label:nil];
            RedNaviMTLComputePipelineState *pipeline = [RedNaviMTLComputePipelineState new];
            pipeline->dev = device;
            pipeline->nbind = 4;
            id<MTLTexture> inputs[] = {frame->color, frame->depth, frame->motion, frame->output};
            for (unsigned i = 0; i < 4; ++i) {
                RedNaviMTLTexture *t = (RedNaviMTLTexture *)inputs[i];
                [table setTexture:rn_mtl4_publish_resource(device, t, &t->publishedResourceID) atIndex:i];
                pipeline->kind[i] = i == 3 ? RN_VK_STORAGE_IMAGE : RN_VK_SAMPLED_IMAGE;
                pipeline->metalIndex[i] = i;
            }
            id<MTL4ComputeCommandEncoder> encoder = [cb computeCommandEncoder];
            [encoder setComputePipelineState:(id)pipeline];
            [encoder setArgumentTable:table];
            [encoder dispatchThreads:MTLSizeMake(frame->output.width, frame->output.height, 1)
                threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [encoder endEncoding];
            return encoder != nil;
        }];
    assert(scaler);
    scaler.colorTexture = fxTexture(device, d.colorTextureFormat, NO);
    scaler.depthTexture = fxTexture(device, d.depthTextureFormat, NO);
    scaler.motionTexture = fxTexture(device, d.motionTextureFormat, NO);
    scaler.outputTexture = fxTexture(device, d.outputTextureFormat, YES);
    [commands beginCommandBufferWithAllocator:allocator];
    scaler.camera = (RNFXCamera){16.5f, .1f, 100.f, 1.f, 1.f, NO};
    [scaler encodeToCommandBuffer:commands];
    __weak id<MTLTexture> original = scaler.colorTexture;
    scaler.colorTexture = nil;
    [commands endCommandBuffer];
    NSArray *records = commands->recording->commands->records;
    assert(records.count == 1 && [records[0] isKindOfClass:[RNDispatch class]]);
    RNDispatch *op = records[0];
    assert(original && (id)op->texs[0] == original && (id)op->texs[1] == scaler.depthTexture);
    assert((id)op->texs[2] == scaler.motionTexture && (id)op->texs[3] == scaler.outputTexture);
    puts("In-tree RedNaviMTL Metal 4 temporal texture recording passed (fixture pipeline, no GPU)");
}

int main(void) {
    if (setenv("RN_VK_DIR", "/nonexistent/rednavi/host-no-icd", 1)) return 2;
    @autoreleasepool { test_metal4_temporal_recording(); }
    return 0;
}
