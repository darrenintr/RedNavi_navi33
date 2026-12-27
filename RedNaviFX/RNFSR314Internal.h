// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once
#import "RNFSR314.h"

typedef enum { RNFXRead, RNFXWrite, RNFXUniform, RNFXSampler, RNFXBufferRead, RNFXBufferWrite } RNFXKind;
typedef struct {
    unsigned binding;
    RNFXKind kind;
    const wchar_t *name;
} RNFXSlot;

typedef struct {
    unsigned pass, variant;
    MTLPixelFormat clearFormat;
    const uint32_t *code;
    size_t bytes;
    MTLSize local;
    unsigned count;
    RNFXSlot slots[32];
} RNFXProgram;

// Slot order matches the compiled program. Textures and constants live
// through RNFXEncode, which captures the textures and copies the constants.
typedef struct {
    __unsafe_unretained id<MTLTexture> texture;
    const void *data;
    size_t bytes;
    __unsafe_unretained id<MTLBuffer> buffer;
} RNFXArgument;

#ifdef __cplusplus
extern "C" {
#endif
__attribute__((visibility("hidden")))
RNTemporalScaler *RNFXCreate314(id<MTLDevice> device, MTLFXTemporalScalerDescriptor *desc);
__attribute__((visibility("hidden")))
RNFrameInterpolator *RNFXCreateInterpolation(id<MTLDevice> device, MTLFXFrameInterpolatorDescriptor *desc);
__attribute__((visibility("hidden")))
id<MTLBuffer> RNFXBuffer(id<MTLDevice> device, size_t length);
__attribute__((visibility("hidden")))
id<MTLTexture> RNFXTexture(id<MTLDevice> device, MTLTextureDescriptor *desc);
__attribute__((visibility("hidden")))
id<MTLComputePipelineState> RNFXPipeline(id<MTLDevice> device, const RNFXProgram *program);
__attribute__((visibility("hidden")))
BOOL RNFXEncode(id<MTL4ComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline,
                const RNFXProgram *program, MTLSize groups, const RNFXArgument *args);
__attribute__((visibility("hidden")))
id<MTL4CommandBuffer> RNFXBegin(id commands, const RNFXFrame *frame);
__attribute__((visibility("hidden")))
BOOL RNFXFinish(id<MTL4CommandBuffer> recording, id commands);
#ifdef __cplusplus
}
#endif
