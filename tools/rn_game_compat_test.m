// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// 3D Game Compatibility & Regression Suite for RedNaviMTL.
// Exercises core rendering patterns required by Unity, Unreal Engine, Godot,
// DXMT, MoltenVK, WebGL2/ANGLE, and WebGPU/Dawn, reporting a per-feature
// PASS/FAIL scorecard without aborting on the first failure.
//
// Usage:
//   ./rn_game_compat_test [--bundle /path/to/RedNaviMTLDriver.bundle]

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0, g_warn = 0;

static void report(const char *name, int status, const char *detail) {
    // status: 0=PASS, 1=FAIL, 2=WARN
    if (status == 0) { g_pass++; printf("[PASS] %-28s %s\n", name, detail ? detail : ""); }
    else if (status == 2) { g_warn++; printf("[WARN] %-28s %s\n", name, detail ? detail : ""); }
    else { g_fail++; printf("[FAIL] %-28s %s\n", name, detail ? detail : ""); }
    fflush(stdout);
}

static id<MTLDevice> open_device(const char *bundlePath) {
    if (!bundlePath || strcmp(bundlePath, "system") == 0) {
        return MTLCreateSystemDefaultDevice();
    }
    NSBundle *b = [NSBundle bundleWithPath:[NSString stringWithUTF8String:bundlePath]];
    if (!b || ![b load]) {
        fprintf(stderr, "Failed to load bundle %s\n", bundlePath);
        return nil;
    }
    Class cls = [b principalClass];
    if (!cls) cls = NSClassFromString(@"RedNaviMTLDevice");
    if (!cls) return nil;
    return [[cls alloc] init];
}

static id<MTLLibrary> compile_msl(id<MTLDevice> dev, NSString *src, NSError **err) {
    MTLCompileOptions *opts = [MTLCompileOptions new];
    return [dev newLibraryWithSource:src options:opts error:err];
}

static void read_rgba8(id<MTLTexture> tex, uint32_t x, uint32_t y, uint8_t out[4]) {
    memset(out, 0, 4);
    [tex getBytes:out bytesPerRow:tex.width * 4 fromRegion:MTLRegionMake2D(x, y, 1, 1) mipmapLevel:0];
}

// ----------------------------------------------------------------------------
// 1. Device capabilities, VRAM reporting, and game-critical limits
// ----------------------------------------------------------------------------
static void test_device_caps(id<MTLDevice> dev) {
    uint64_t wss = dev.recommendedMaxWorkingSetSize;
    uint64_t ded = [dev respondsToSelector:sel_registerName("dedicatedMemorySize")]
        ? ((uint64_t(*)(id, SEL))objc_msgSend)(dev, sel_registerName("dedicatedMemorySize")) : 0;
    uint64_t maxWss = [dev respondsToSelector:sel_registerName("maxWorkingSetSize")]
        ? ((uint64_t(*)(id, SEL))objc_msgSend)(dev, sel_registerName("maxWorkingSetSize")) : 0;
    uint64_t maxVTex = [dev respondsToSelector:sel_registerName("maxVertexTextures")]
        ? ((uint64_t(*)(id, SEL))objc_msgSend)(dev, sel_registerName("maxVertexTextures")) : 0;
    uint64_t maxVSmp = [dev respondsToSelector:sel_registerName("maxVertexSamplers")]
        ? ((uint64_t(*)(id, SEL))objc_msgSend)(dev, sel_registerName("maxVertexSamplers")) : 0;
    uint64_t maxFTex = [dev respondsToSelector:sel_registerName("maxFragmentTextures")]
        ? ((uint64_t(*)(id, SEL))objc_msgSend)(dev, sel_registerName("maxFragmentTextures")) : 0;
    BOOL m3 = [dev supportsFamily:MTLGPUFamilyMetal3];
    BOOL mac2 = [dev supportsFamily:MTLGPUFamilyMac2];
    BOOL vamp2 = [dev supportsVertexAmplificationCount:2];

    char msg[256];
    snprintf(msg, sizeof(msg), "name=%s Mac2=%d Metal3=%d wss=%.1fGiB ded=%.1fGiB maxWss=%.1fGiB vTex=%llu vSmp=%llu fTex=%llu vamp2=%d",
             dev.name.UTF8String, mac2, m3, (double)wss / (1024.0*1024.0*1024.0),
             (double)ded / (1024.0*1024.0*1024.0), (double)maxWss / (1024.0*1024.0*1024.0),
             (unsigned long long)maxVTex, (unsigned long long)maxVSmp, (unsigned long long)maxFTex, vamp2);
    if (!mac2 || wss == 0 || ded == 0 || maxWss == 0 || maxVTex == 0 || maxVSmp == 0)
        report("device_caps_and_vram", 1, msg);
    else if (maxFTex < 128)
        report("device_caps_and_vram", 2, msg);
    else
        report("device_caps_and_vram", 0, msg);
}

// ----------------------------------------------------------------------------
// 2. 3D Depth-tested draw + baseVertex/baseInstance + depth clip + depth bias
// ----------------------------------------------------------------------------
static void test_draw_3d_depth(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VIn { float3 pos [[attribute(0)]]; float4 col [[attribute(1)]]; };\n"
        "struct VOut { float4 pos [[position]]; float4 col; };\n"
        "vertex VOut vs_main(VIn in [[stage_in]], uint iid [[instance_id]]) {\n"
        "  VOut o; o.pos = float4(in.pos, 1.0); o.col = in.col; if (iid == 3u) o.col.b = 1.0; return o;\n"
        "}\n"
        "fragment float4 fs_main(VOut in [[stage_in]]) { return in.col; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = compile_msl(dev, src, &err);
    if (!lib) { report("draw_3d_depth", 1, err.localizedDescription.UTF8String); return; }

    MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
    vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = 32; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_main"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_main"];
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) { report("draw_3d_depth", 1, err.localizedDescription.UTF8String); return; }

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLess;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:dsd];

    // Vertex 0..2: unused padding (tests baseVertex=3); 3..5: near green (z=0.25); 6..8: far red (z=0.75)
    struct V { float x, y, z, pad, r, g, b, a; } verts[9] = {
        {0,0,0,0, 1,1,1,1}, {0,0,0,0, 1,1,1,1}, {0,0,0,0, 1,1,1,1},
        {-1,-1,0.25f,0, 0,1,0,1}, {3,-1,0.25f,0, 0,1,0,1}, {-1,3,0.25f,0, 0,1,0,1},
        {-1,-1,0.75f,0, 1,0,0,1}, {3,-1,0.75f,0, 1,0,0,1}, {-1,3,0.75f,0, 1,0,0,1},
    };
    uint16_t idx[6] = {0, 1, 2, 3, 4, 5};
    id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> ctex = [dev newTextureWithDescriptor:cd];

    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
    dd.usage = MTLTextureUsageRenderTarget;
    dd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dtex = [dev newTextureWithDescriptor:dd];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = ctex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.depthAttachment.texture = dtex;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.clearDepth = 1.0;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:ds];
    [enc setDepthClipMode:MTLDepthClipModeClamp];
    [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    // Draw near green first with baseVertex=3, baseInstance=3 (sets blue=1 -> cyan 0,255,255)
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:3 baseInstance:3];
    // Draw far red second; depth test MUST reject it!
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:6 instanceCount:1 baseVertex:3 baseInstance:0];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:ctex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t px[4];
    read_rgba8(ctex, 16, 16, px);
    char msg[128];
    snprintf(msg, sizeof(msg), "px=(%u,%u,%u,%u) want=(0,255,255,255) err=%s",
             px[0], px[1], px[2], px[3], cb.error ? cb.error.localizedDescription.UTF8String : "none");
    report("draw_3d_depth", (!cb.error && px[0] < 5 && px[1] > 250 && px[2] > 250) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 3. Zero-instance draw must be a no-op (catches rn_vk instance_count ? : 1 bug)
// ----------------------------------------------------------------------------
static void test_zero_instance_draw(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "vertex float4 vs_tri(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
        "  return float4(p[vid], 0, 1);\n"
        "}\n"
        "fragment float4 fs_red() { return float4(1, 0, 0, 1); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = compile_msl(dev, src, &err);
    if (!lib) { report("zero_instance_draw", 1, err.localizedDescription.UTF8String); return; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_red"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) { report("zero_instance_draw", 1, err.localizedDescription.UTF8String); return; }

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> ctex = [dev newTextureWithDescriptor:cd];

    uint16_t idx[3] = {0, 1, 2};
    id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = ctex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:0];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:ctex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t px[4];
    read_rgba8(ctex, 8, 8, px);
    char msg[128];
    snprintf(msg, sizeof(msg), "px=(%u,%u,%u,%u) want=(0,0,255,255)", px[0], px[1], px[2], px[3]);
    report("zero_instance_draw", (!cb.error && px[0] < 5 && px[2] > 250) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 4. Deferred MRT + partial-attachment & no-depth pipeline inside same pass
// ----------------------------------------------------------------------------
static void test_mrt_partial_pipeline(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "vertex float4 vs_fsq(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} }; return float4(p[vid], 0.5, 1);\n"
        "}\n"
        "struct GOut { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };\n"
        "fragment GOut fs_mrt() { return { float4(0,1,0,1), float4(0,0,1,1) }; }\n"
        "fragment float4 fs_rt0_only() { return float4(1,1,0,1); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = compile_msl(dev, src, &err);
    if (!lib) { report("mrt_partial_pipeline", 1, err.localizedDescription.UTF8String); return; }

    MTLRenderPipelineDescriptor *pdFull = [MTLRenderPipelineDescriptor new];
    pdFull.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
    pdFull.fragmentFunction = [lib newFunctionWithName:@"fs_mrt"];
    pdFull.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pdFull.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pdFull.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> psoFull = [dev newRenderPipelineStateWithDescriptor:pdFull error:&err];

    // Partial pipeline: ONLY RT0 declared, NO depth format declared (valid in Metal!).
    MTLRenderPipelineDescriptor *pdPart = [MTLRenderPipelineDescriptor new];
    pdPart.vertexFunction = [lib newFunctionWithName:@"vs_fsq"];
    pdPart.fragmentFunction = [lib newFunctionWithName:@"fs_rt0_only"];
    pdPart.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> psoPart = [dev newRenderPipelineStateWithDescriptor:pdPart error:&err];
    if (!psoFull || !psoPart) { report("mrt_partial_pipeline", 1, err.localizedDescription.UTF8String); return; }

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> rt0 = [dev newTextureWithDescriptor:cd];
    id<MTLTexture> rt1 = [dev newTextureWithDescriptor:cd];
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
    dd.usage = MTLTextureUsageRenderTarget;
    dd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dtex = [dev newTextureWithDescriptor:dd];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = rt0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[1].texture = rt1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
    rpd.depthAttachment.texture = dtex; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:psoFull];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc setRenderPipelineState:psoPart];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:rt0];
    [blit synchronizeResource:rt1];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t p0[4], p1[4];
    read_rgba8(rt0, 8, 8, p0);
    read_rgba8(rt1, 8, 8, p1);
    char msg[160];
    snprintf(msg, sizeof(msg), "rt0=(%u,%u,%u) want=(255,255,0) rt1=(%u,%u,%u) want=(0,0,255) err=%s",
             p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], cb.error ? cb.error.localizedDescription.UTF8String : "none");
    report("mrt_partial_pipeline", (!cb.error && p0[0] > 250 && p0[1] > 250 && p1[2] > 250) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 5. 4x MSAA render + hardware resolve
// ----------------------------------------------------------------------------
static void test_msaa_resolve(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "vertex float4 vs_half(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {1,-1}, {-1,1} }; return float4(p[vid], 0, 1);\n"
        "}\n"
        "fragment float4 fs_w() { return float4(1, 1, 1, 1); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = compile_msl(dev, src, &err);
    if (!lib) { report("msaa_resolve", 1, err.localizedDescription.UTF8String); return; }

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_half"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_w"];
    pd.rasterSampleCount = 4;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) { report("msaa_resolve", 1, err.localizedDescription.UTF8String); return; }

    MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
    md.textureType = MTLTextureType2DMultisample;
    md.sampleCount = 4;
    md.usage = MTLTextureUsageRenderTarget;
    md.storageMode = MTLStorageModePrivate;
    id<MTLTexture> msTex = [dev newTextureWithDescriptor:md];

    MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
    rd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    rd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> resTex = [dev newTextureWithDescriptor:rd];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = msTex;
    rpd.colorAttachments[0].resolveTexture = resTex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    [enc setRenderPipelineState:pso];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:resTex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t inside[4], outside[4];
    read_rgba8(resTex, 4, 28, inside);
    read_rgba8(resTex, 28, 4, outside);
    char msg[128];
    snprintf(msg, sizeof(msg), "inside=(%u,%u,%u) outside=(%u,%u,%u) err=%s",
             inside[0], inside[1], inside[2], outside[0], outside[1], outside[2],
             cb.error ? cb.error.localizedDescription.UTF8String : "none");
    report("msaa_4x_resolve", (!cb.error && inside[0] > 250 && outside[0] < 5) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 6. Shadow map (depth-only pass) + PCF sampler_compare
// ----------------------------------------------------------------------------
static void test_shadow_compare(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "vertex float4 vs_shadow(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} }; return float4(p[vid], 0.4, 1);\n"
        "}\n"
        "struct VOut { float4 pos [[position]]; float2 uv; };\n"
        "vertex VOut vs_lit(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} };\n"
        "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
        "}\n"
        "fragment float4 fs_lit(VOut in [[stage_in]], depth2d<float> sm [[texture(0)]], sampler cmp [[sampler(0)]]) {\n"
        "  float lit = sm.sample_compare(cmp, float2(0.5, 0.5), 0.2);\n"
        "  float shd = sm.sample_compare(cmp, float2(0.5, 0.5), 0.8);\n"
        "  return float4(lit, shd, 0, 1);\n"
        "}\n";
    NSError *err = nil;
    id<MTLLibrary> lib = compile_msl(dev, src, &err);
    if (!lib) { report("shadow_map_compare", 1, err.localizedDescription.UTF8String); return; }

    MTLRenderPipelineDescriptor *sp = [MTLRenderPipelineDescriptor new];
    sp.vertexFunction = [lib newFunctionWithName:@"vs_shadow"];
    sp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> shadowPso = [dev newRenderPipelineStateWithDescriptor:sp error:&err];

    MTLRenderPipelineDescriptor *lp = [MTLRenderPipelineDescriptor new];
    lp.vertexFunction = [lib newFunctionWithName:@"vs_lit"];
    lp.fragmentFunction = [lib newFunctionWithName:@"fs_lit"];
    lp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> litPso = [dev newRenderPipelineStateWithDescriptor:lp error:&err];
    if (!shadowPso || !litPso) { report("shadow_map_compare", 1, err.localizedDescription.UTF8String); return; }

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionAlways;
    dsd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds = [dev newDepthStencilStateWithDescriptor:dsd];

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.compareFunction = MTLCompareFunctionLessEqual;
    id<MTLSamplerState> cmpSmp = [dev newSamplerStateWithDescriptor:sd];

    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
    dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    dd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> smTex = [dev newTextureWithDescriptor:dd];

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> ctex = [dev newTextureWithDescriptor:cd];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor new];
    rp1.depthAttachment.texture = smTex;
    rp1.depthAttachment.loadAction = MTLLoadActionClear;
    rp1.depthAttachment.clearDepth = 1.0;
    rp1.depthAttachment.storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
    [e1 setRenderPipelineState:shadowPso];
    [e1 setDepthStencilState:ds];
    [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e1 endEncoding];

    MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor new];
    rp2.colorAttachments[0].texture = ctex;
    rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
    [e2 setRenderPipelineState:litPso];
    [e2 setFragmentTexture:smTex atIndex:0];
    [e2 setFragmentSamplerState:cmpSmp atIndex:0];
    [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e2 endEncoding];

    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:ctex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t px[4];
    read_rgba8(ctex, 8, 8, px);
    char msg[128];
    snprintf(msg, sizeof(msg), "lit=%u(want 255) shd=%u(want 0) err=%s",
             px[0], px[1], cb.error ? cb.error.localizedDescription.UTF8String : "none");
    report("shadow_map_compare", (!cb.error && px[0] > 250 && px[1] < 5) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 7. Compute cull -> indirect indexed draw
// ----------------------------------------------------------------------------
static void test_compute_indirect_draw(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct DrawArgs { uint indexCount; uint instanceCount; uint indexStart; int baseVertex; uint baseInstance; };\n"
        "kernel void cs_cull(device DrawArgs *out [[buffer(0)]]) {\n"
        "  out[0] = { 3u, 1u, 0u, 0, 0u };\n"
        "}\n"
        "vertex float4 vs_ind(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} }; return float4(p[vid], 0, 1);\n"
        "}\n"
        "fragment float4 fs_ind() { return float4(0.2, 0.8, 0.4, 1.0); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = compile_msl(dev, src, &err);
    if (!lib) { report("compute_indirect_draw", 1, err.localizedDescription.UTF8String); return; }
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_cull"] error:&err];
    MTLRenderPipelineDescriptor *rpd0 = [MTLRenderPipelineDescriptor new];
    rpd0.vertexFunction = [lib newFunctionWithName:@"vs_ind"];
    rpd0.fragmentFunction = [lib newFunctionWithName:@"fs_ind"];
    rpd0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:rpd0 error:&err];
    if (!cps || !rps) { report("compute_indirect_draw", 1, err.localizedDescription.UTF8String); return; }

    id<MTLBuffer> indBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModePrivate];
    uint16_t idx[3] = {0, 1, 2};
    id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> ctex = [dev newTextureWithDescriptor:cd];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:cps];
    [ce setBuffer:indBuf offset:0 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [ce endEncoding];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = ctex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
    [re setRenderPipelineState:rps];
    [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:indBuf indirectBufferOffset:0];
    [re endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:ctex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t px[4];
    read_rgba8(ctex, 8, 8, px);
    char msg[128];
    snprintf(msg, sizeof(msg), "px=(%u,%u,%u) want=(51,204,102) err=%s",
             px[0], px[1], px[2], cb.error ? cb.error.localizedDescription.UTF8String : "none");
    report("compute_indirect_draw", (!cb.error && abs((int)px[1] - 204) < 6 && abs((int)px[2] - 102) < 6) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 8. Mipmap generation + HDR formats + sRGB<->Linear blit copy
// ----------------------------------------------------------------------------
static void test_textures_and_blits(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
    md.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    md.storageMode = MTLStorageModeManaged;
    id<MTLTexture> mipTex = [dev newTextureWithDescriptor:md];
    uint8_t *src = malloc(64 * 64 * 4);
    for (int i = 0; i < 64 * 64; i++) { src[i*4+0] = 200; src[i*4+1] = 100; src[i*4+2] = 50; src[i*4+3] = 255; }
    [mipTex replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:src bytesPerRow:64 * 4];
    free(src);

    MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB width:64 height:64 mipmapped:NO];
    sd.usage = MTLTextureUsageShaderRead;
    sd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> srgbTex = [dev newTextureWithDescriptor:sd];

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit generateMipmapsForTexture:mipTex];
    [blit copyFromTexture:mipTex sourceSlice:0 sourceLevel:0 toTexture:srgbTex destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:1];
    [blit synchronizeResource:mipTex];
    [blit synchronizeResource:srgbTex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t m6[4] = {0}, sr[4] = {0};
    [mipTex getBytes:m6 bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:6];
    read_rgba8(srgbTex, 0, 0, sr);
    char msg[160];
    snprintf(msg, sizeof(msg), "mip6=(%u,%u,%u) srgbCopy=(%u,%u,%u) err=%s",
             m6[0], m6[1], m6[2], sr[0], sr[1], sr[2], cb.error ? cb.error.localizedDescription.UTF8String : "none");
    report("mipmaps_and_srgb_copy", (!cb.error && abs((int)m6[0] - 200) < 4 && abs((int)sr[0] - 200) < 4) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 9. MTLHeap (WriteCombined) + MTLFence + MTLSharedEvent
// ----------------------------------------------------------------------------
static void test_heap_and_sync(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = 4 * 1024 * 1024;
    hd.storageMode = MTLStorageModeShared;
    hd.cpuCacheMode = MTLCPUCacheModeWriteCombined;
    id<MTLHeap> heapWC = [dev newHeapWithDescriptor:hd];

    id<MTLSharedEvent> ev = [dev newSharedEvent];
    id<MTLFence> fence = [dev newFence];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    [cb encodeSignalEvent:ev value:42];
    [cb commit];
    [cb waitUntilCompleted];

    char msg[128];
    snprintf(msg, sizeof(msg), "heapWC=%s fence=%s sharedEvent=%llu",
             heapWC ? "OK" : "NIL", fence ? "OK" : "NIL", (unsigned long long)ev.signaledValue);
    report("heap_wc_and_sync", (heapWC && fence && ev.signaledValue == 42) ? 0 : 1, msg);
}

// ----------------------------------------------------------------------------
// 10. Argument Buffer Tier 2 + reflection overload + 600 bindless draws
// ----------------------------------------------------------------------------
static void test_argbuf_tier2_stress(id<MTLDevice> dev, id<MTLCommandQueue> q) {
    NSString *src = @
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct Args { constant float4 *col [[id(0)]]; };\n"
        "vertex float4 vs_ab(uint vid [[vertex_id]]) {\n"
        "  float2 p[3] = { {-1,-1}, {3,-1}, {-1,3} }; return float4(p[vid], 0, 1);\n"
        "}\n"
        "fragment float4 fs_ab(constant Args &args [[buffer(0)]]) { return *args.col; }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = compile_msl(dev, src, &err);
    if (!lib) { report("argbuf_tier2_stress", 1, err.localizedDescription.UTF8String); return; }
    id<MTLFunction> fs = [lib newFunctionWithName:@"fs_ab"];

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    MTLAutoreleasedArgument refl = nil;
    id<MTLArgumentEncoder> encRefl = [fs newArgumentEncoderWithBufferIndex:0 reflection:&refl];
#pragma clang diagnostic pop
    id<MTLArgumentEncoder> encPlain = [fs newArgumentEncoderWithBufferIndex:0];
    if (!encPlain) { report("argbuf_tier2_stress", 1, "newArgumentEncoderWithBufferIndex returned nil"); return; }

    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"vs_ab"];
    pd.fragmentFunction = fs;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso) { report("argbuf_tier2_stress", 1, err.localizedDescription.UTF8String); return; }

    float col[4] = {0.25f, 0.5f, 0.75f, 1.0f};
    id<MTLBuffer> colBuf = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
    id<MTLBuffer> argBuf = [dev newBufferWithLength:encPlain.encodedLength options:MTLResourceStorageModeShared];
    [encPlain setArgumentBuffer:argBuf offset:0];
    [encPlain setBuffer:colBuf offset:0 atIndex:0];

    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    cd.storageMode = MTLStorageModeManaged;
    id<MTLTexture> ctex = [dev newTextureWithDescriptor:cd];

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor new];
    rpd.colorAttachments[0].texture = ctex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
    [re setRenderPipelineState:pso];
    [re useResource:colBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [re setFragmentBuffer:argBuf offset:0 atIndex:0];
    // 600 draws exceeds RN_HEAP_HEADER_RING=512 if root table wraps unsafely!
    for (int i = 0; i < 600; i++)
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:ctex];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];

    uint8_t px[4];
    read_rgba8(ctex, 8, 8, px);
    char msg[160];
    snprintf(msg, sizeof(msg), "encWithRefl=%s px=(%u,%u,%u) want=(64,128,191) err=%s",
             encRefl ? "OK" : "NIL", px[0], px[1], px[2],
             cb.error ? cb.error.localizedDescription.UTF8String : "none");
    int ok = (!cb.error && encRefl != nil && abs((int)px[0] - 64) < 5 && abs((int)px[1] - 128) < 5 && abs((int)px[2] - 191) < 5);
    report("argbuf_tier2_stress", ok ? 0 : 1, msg);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundle = "system";
        for (int i = 1; i + 1 < argc; i++)
            if (strcmp(argv[i], "--bundle") == 0) bundle = argv[i + 1];

        id<MTLDevice> dev = open_device(bundle);
        if (!dev) { fprintf(stderr, "Failed to open Metal device (%s)\n", bundle); return 2; }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) { fprintf(stderr, "Failed to create MTLCommandQueue\n"); return 2; }

        printf("=== RedNavi 3D Game Compatibility Suite (%s) ===\n", dev.name.UTF8String);
        test_device_caps(dev);
        test_draw_3d_depth(dev, q);
        test_zero_instance_draw(dev, q);
        test_mrt_partial_pipeline(dev, q);
        test_msaa_resolve(dev, q);
        test_shadow_compare(dev, q);
        test_compute_indirect_draw(dev, q);
        test_textures_and_blits(dev, q);
        test_heap_and_sync(dev, q);
        test_argbuf_tier2_stress(dev, q);

        printf("=== Summary: %d PASS, %d WARN, %d FAIL ===\n", g_pass, g_warn, g_fail);
        return g_fail ? 1 : 0;
    }
}
