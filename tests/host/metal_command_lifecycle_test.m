// Exercise the production Metal lifecycle and IOSurface copy helpers in a host
// process. The stub body controls queue acceptance without loading an ICD.
#import "../../RedNaviMTL/compute.m"
#include "rn_vk_video.h"
#include <assert.h>
#include <vulkan/vulkan.h>

int rn_diag;
void rn_log(const char *format, ...) { (void)format; }

@interface RNHostCommand : RedNaviMTLCommandBuffer {
@public
    dispatch_semaphore_t runnable, finish;
    BOOL reject;
}
@end

@implementation RNHostCommand
- (BOOL)commitBodyWithFrame:(RNFrameResources *)frame {
    assert(!frame && self->st == MTLCommandBufferStatusCommitted);
    if (runnable) dispatch_semaphore_wait(runnable, DISPATCH_TIME_FOREVER);
    if (reject) [self fail:@"mock rejected the submission"];
    else {
        [self publishScheduled];
        if (finish) dispatch_semaphore_wait(finish, DISPATCH_TIME_FOREVER);
    }
    return NO;
}
@end

static void test_callbacks(void) {
    dispatch_queue_t worker = dispatch_queue_create("test.execute", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t handlers = dispatch_queue_create("test.handlers", DISPATCH_QUEUE_SERIAL);
    RNHostCommand *command = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:handlers];
    command->runnable = dispatch_semaphore_create(0);
    command->finish = dispatch_semaphore_create(0);
    dispatch_semaphore_t scheduled = dispatch_semaphore_create(0);
    __block unsigned calls = 0;
    [command addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
        assert(buffer.status == MTLCommandBufferStatusScheduled);
        calls++;
        dispatch_semaphore_signal(scheduled);
        [buffer waitUntilCompleted]; // wait on the milestone without waiting on this handler
        assert(buffer.status == MTLCommandBufferStatusCompleted);
    }];
    [command addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        [buffer waitUntilScheduled];
        [buffer waitUntilCompleted];
        assert(calls++ == 1 && buffer.status == MTLCommandBufferStatusCompleted);
    }];
    [command commit];
    [command commit];
    assert(command.status == MTLCommandBufferStatusCommitted);
    dispatch_semaphore_signal(command->runnable);
    assert(!dispatch_semaphore_wait(scheduled, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(command.status == MTLCommandBufferStatusScheduled);
    dispatch_semaphore_signal(command->finish);
    [command waitUntilScheduled];
    [command waitUntilCompleted];
    assert(calls == 2);

    RNHostCommand *error = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:handlers];
    error->reject = YES;
    [error addScheduledHandler:^(id<MTLCommandBuffer> buffer) { abort(); }];
    [error addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        assert(buffer.status == MTLCommandBufferStatusError && buffer.error);
        calls++;
    }];
    [error commit];
    [error waitUntilScheduled];
    [error waitUntilCompleted];
    assert(calls == 3);

    RNHostCommand *sync = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:nil handlers:handlers];
    [sync commit];
    assert(sync.status == MTLCommandBufferStatusCompleted);
    [sync waitUntilScheduled];
    [sync waitUntilCompleted];
}

static void test_submitted(void) {
    dispatch_queue_t worker = dispatch_queue_create("test.submitted", DISPATCH_QUEUE_SERIAL);
    RNHostCommand *command = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    command->finish = dispatch_semaphore_create(0);
    dispatch_semaphore_t submitted = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        [command commitAndWaitUntilSubmitted];
        dispatch_semaphore_signal(submitted);
    });
    assert(!dispatch_semaphore_wait(submitted, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(command.status == MTLCommandBufferStatusScheduled);
    dispatch_semaphore_signal(command->finish);
    [command waitUntilCompleted];
    assert(command.status == MTLCommandBufferStatusCompleted);
}

static void test_reservation(void) {
    RNFrameResources *first = [RNFrameResources new];
    [first->reads addObject:@100];
    [first->writes addObject:@200];
    [first->reads addObject:@400];
    [first->stagingUploads addObject:@400];
    RNFrameResources *second = [RNFrameResources new];
    [second->reads addObject:@100];
    [second->writes addObject:@300];
    RNFrameResources *writer = [RNFrameResources new];
    [writer->writes addObject:@100];
    [writer->writes addObject:@200];
    RNFrameResources *reader = [RNFrameResources new];
    [reader->reads addObject:@200];
    RNFrameResources *staging = [RNFrameResources new];
    [staging->reads addObject:@400];

    rn_frame_enter(first);
    assert(rn_frame_available(second)); // Read sharing is allowed.
    assert(!rn_frame_available(writer) && !rn_frame_available(reader) && !rn_frame_available(staging));
    rn_frame_enter(second);
    NSMutableArray<RNFrameResources *> *fillers = [NSMutableArray new];
    for (unsigned s = 2; s < RN_VK_FRAME_SLOTS; s++) {
        RNFrameResources *extra = [RNFrameResources new];
        assert(rn_frame_available(extra));
        rn_frame_enter(extra);
        [fillers addObject:extra];
    }
    assert(!rn_frame_available([RNFrameResources new]));
    for (RNFrameResources *extra in fillers) rn_frame_leave(extra);
    rn_frame_leave(first);
    assert(!rn_frame_available(writer) && rn_frame_available(reader) && rn_frame_available(staging));
    rn_frame_leave(second);
    assert(rn_frame_available(writer));
    rn_frame_enter(nil);
    assert(!rn_frame_available(first));
    rn_frame_leave(nil);

    // W4/W5/W6: GPU blits and zero-copy buffers qualify for async frames; overlapping blits stay sync.
    RedNaviMTLBuffer *srcBuf = [RedNaviMTLBuffer new], *dstBuf = [RedNaviMTLBuffer new];
    srcBuf->b = (rn_vk_buffer *)(uintptr_t)0x10; srcBuf->len = 4096; srcBuf->userPtr = (void *)0x1000; srcBuf->userZeroCopy = YES;
    dstBuf->b = (rn_vk_buffer *)(uintptr_t)0x20; dstBuf->len = 4096;
    RNBlit *copyBlit = [RNBlit new];
    copyBlit->kind = 3; copyBlit->sb = srcBuf; copyBlit->db = dstBuf; copyBlit->soff = 0; copyBlit->doff = 0; copyBlit->size = 256;
    RNFrameResources *blitFrame = rn_frame_resources(@[copyBlit]);
    assert(blitFrame && [blitFrame->reads containsObject:srcBuf] && [blitFrame->writes containsObject:dstBuf]);
    RNBlit *overlap = [RNBlit new];
    overlap->kind = 3; overlap->sb = dstBuf; overlap->db = dstBuf; overlap->soff = 0; overlap->doff = 64; overlap->size = 128;
    assert(!rn_frame_resources(@[overlap]));
    srcBuf->b = NULL; dstBuf->b = NULL; srcBuf->userPtr = NULL;
}

@interface RNMockSurfaceTexture : RedNaviMTLTexture {
@public
    unsigned imports;
}
@end
@implementation RNMockSurfaceTexture
- (BOOL)syncFromSurface { imports++; return YES; }
@end

static void test_event_boundaries(void) {
    RNMockSurfaceTexture *producer = [RNMockSurfaceTexture new], *consumer = [RNMockSurfaceTexture new];
    static const uint8_t data;
    // Use a client backing for import discovery without opening Vulkan.
    producer->srcRaw = consumer->srcRaw = &data;
    RNBlit *write = [RNBlit new], *read = [RNBlit new];
    write->dt = producer;
    read->st = consumer;
    NSArray *work = @[write, [RNEventOp new], read];
    NSMutableOrderedSet *written = [NSMutableOrderedSet new];
    assert(rn_import_segment(work, 0, written));
    assert(producer->imports == 1 && consumer->imports == 0 && [written containsObject:producer]);
    assert(rn_import_segment(work, 2, written));
    assert(producer->imports == 1 && consumer->imports == 1 && !written.count);
}

static void test_iosurface_rows(void) {
    const size_t width = 3840, rows = 2160, row = width * 4, pitch = row + 64;
    NSDictionary *properties = @{
        (__bridge NSString *)kIOSurfaceWidth: @(width),
        (__bridge NSString *)kIOSurfaceHeight: @(rows),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch)};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    assert(surface && IOSurfaceGetBytesPerRow(surface) == pitch);
    uint8_t *mirror = calloc(rows, row);
    assert(mirror && IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess);
    uint8_t *pixels = IOSurfaceGetBaseAddress(surface);
    assert(pixels);
    memset(pixels, 0, rows * pitch);
    pixels[4 * pitch + row] = 0xa5;
    assert(IOSurfaceUnlock(surface, 0, NULL) == kIOReturnSuccess);
    const uint32_t seed = IOSurfaceGetSeed(surface);
    // Two dirty rows in separate worker stripes, with the seed held constant.
    pixels[4 * pitch] = 1;
    pixels[(rows - 1) * pitch + row - 1] = 2;
    assert(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    rn_row_damage damage;
    assert(rn_copy_surface_pixels(mirror, row, pixels, pitch, row, rows, YES, "test", NO, &damage) == 2 * row);
    assert(damage.first == 4 && damage.end == rows && mirror[4 * row] == 1 && mirror[rows * row - 1] == 2);
    assert(!rn_copy_surface_pixels(mirror, row, pixels, pitch, row, rows, YES, "test", NO, &damage));
    assert(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    assert(IOSurfaceGetSeed(surface) == seed);

    assert(IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess);
    mirror[4 * row] = 3;
    assert(rn_copy_surface_pixels(pixels, pitch, mirror, row, row, rows, YES, "test", YES, &damage) == row);
    assert(IOSurfaceUnlock(surface, 0, NULL) == kIOReturnSuccess);
    assert(pixels[4 * pitch] == 3 && pixels[4 * pitch + row] == 0xa5);
    free(mirror);
    CFRelease(surface);
}

static void test_texture_idle_and_surface_reads(void) {
    RedNaviMTLTexture *texture = [RedNaviMTLTexture new];
    RedNaviMTLTexture *surfaceTexture = [RedNaviMTLTexture new];
    RNFrameResources *first = [RNFrameResources new];
    [first->reads addObject:texture];
    [first->surfaceReads addObject:surfaceTexture];
    RNFrameResources *second = [RNFrameResources new];
    [second->surfaceReads addObject:surfaceTexture];

    rn_frame_enter(first);
    assert(!rn_frame_available(second));
    dispatch_semaphore_t entered = dispatch_semaphore_create(0);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        dispatch_semaphore_signal(entered);
        rn_wait_for_texture_idle(texture);
        dispatch_semaphore_signal(done);
    });
    assert(!dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0);
    rn_frame_leave(first);
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(rn_frame_available(second));
}

static void test_swizzle_and_encoder_fixes(void) {
    const MTLTextureSwizzleChannels idSwz = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha};
    const MTLTextureSwizzleChannels swapRB = {MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha};
    const MTLTextureSwizzleChannels oneRed = {MTLTextureSwizzleOne, MTLTextureSwizzleOne, MTLTextureSwizzleOne, MTLTextureSwizzleRed};
    unsigned comp[4];
    assert(rn_vk_swizzle_of(idSwz, comp) == NULL);
    assert(rn_vk_swizzle_of(oneRed, comp) == comp && comp[0] == 2 && comp[1] == 2 && comp[2] == 2 && comp[3] == 3);
    const MTLTextureSwizzleChannels doubled = rn_compose_swizzle(swapRB, swapRB);
    assert(rn_swizzle_is_default(doubled));
    const MTLTextureSwizzleChannels chained = rn_compose_swizzle(swapRB, oneRed);
    assert(chained.red == MTLTextureSwizzleOne && chained.alpha == MTLTextureSwizzleBlue);

    unsigned factor = 0;
    assert(rn_vk_blend_factor(MTLBlendFactorSource1Color, &factor) && factor == 15);
    assert(rn_vk_blend_factor(MTLBlendFactorOneMinusSource1Alpha, &factor) && factor == 18);

    RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:nil executionQueue:nil handlers:nil];
    RNRenderPass *pass = [RNRenderPass new];
    pass->draws = [NSMutableArray new];
    RedNaviMTLRenderCommandEncoder *re = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:pass];
    RedNaviMTLRenderPipelineState *pso = [RedNaviMTLRenderPipelineState new];
    [re setRenderPipelineState:(id<MTLRenderPipelineState>)pso];
    RedNaviMTLBuffer *buf30 = [RedNaviMTLBuffer new];
    RedNaviMTLTexture *tex20 = [RedNaviMTLTexture new];
    RedNaviMTLSamplerState *samp = [RedNaviMTLSamplerState new];
    [re setVertexBuffer:(id<MTLBuffer>)buf30 offset:64 atIndex:30];
    [re setVertexBufferOffset:128 atIndex:30];
    [re setFragmentTexture:(id<MTLTexture>)tex20 atIndex:20];
    [re setFragmentSamplerState:(id<MTLSamplerState>)samp lodMinClamp:0.0f lodMaxClamp:4.0f atIndex:3];
    const MTLViewport vp = {10, 20, 300, 200, 0.0, 1.0};
    const MTLScissorRect sc = {5, 6, 100, 80};
    [re setViewports:&vp count:1];
    [re setScissorRects:&sc count:1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    RNDraw *dw = pass->draws.lastObject;
    assert(dw && dw->bufs[0][30] == buf30 && dw->offs[0][30] == 128 && dw->texs[1][20] == tex20 && dw->samps[1][3] == samp);
    assert(dw->hasViewport && dw->viewport[0] == 10 && dw->viewport[2] == 300);
    assert(dw->hasScissor && dw->scissor[0] == 5 && dw->scissor[3] == 80);

    RedNaviMTLComputeCommandEncoder *ce = [[RedNaviMTLComputeCommandEncoder alloc] initWithCommandBuffer:cb];
    RedNaviMTLComputePipelineState *cpso = [RedNaviMTLComputePipelineState new];
    [ce setComputePipelineState:(id<MTLComputePipelineState>)cpso];
    [ce setBuffer:(id<MTLBuffer>)buf30 offset:32 atIndex:25];
    [ce setBufferOffset:96 atIndex:25];
    [ce setTexture:(id<MTLTexture>)tex20 atIndex:22];
    const id<MTLSamplerState> samps[1] = {(id<MTLSamplerState>)samp};
    const float mins[1] = {0.0f}, maxs[1] = {2.0f};
    [ce setSamplerStates:samps lodMinClamps:mins lodMaxClamps:maxs withRange:NSMakeRange(2, 1)];
    [ce setThreadgroupMemoryLength:4096 atIndex:0];
    [ce setThreadgroupMemoryLength:256 atIndex:3];
    [ce setThreadgroupMemoryLength:128 atIndex:RN_MTL_MAX_THREADGROUP];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    RNDispatch *dp = cb->records.lastObject;
    assert(dp && dp->bufs[25] == buf30 && dp->offs[25] == 96 && dp->texs[22] == tex20 && dp->samps[2] == samp);
    assert(dp->tgBytes[0] == 4096 && dp->tgBytes[3] == 256 && dp->tgBytes[1] == 0);

    rn_air_kernel_info kinfo;
    memset(&kinfo, 0, sizeof(kinfo));
    kinfo.binding_count = 4;
    kinfo.bindings[0] = (rn_air_binding){.metal_index = 0, .binding = 0, .writable = 0, .kind = RN_AIR_BUFFER};
    kinfo.bindings[1] = (rn_air_binding){.metal_index = 0, .binding = 0, .writable = 1, .kind = RN_AIR_THREADGROUP_BUFFER, .dim = 0};
    kinfo.bindings[2] = (rn_air_binding){.metal_index = 0, .binding = 32, .writable = 0, .kind = RN_AIR_NULL_TEXTURE, .dim = 1};
    kinfo.bindings[3] = (rn_air_binding){.metal_index = 3, .binding = 0, .writable = 1, .kind = RN_AIR_THREADGROUP_BUFFER, .dim = 256};
    rn_vk_binding vbinds[RN_VK_MAX_BINDINGS];
    rn_vk_sampler_desc vsds[RN_VK_MAX_BINDINGS];
    unsigned vmi[RN_VK_MAX_BINDINGS], vkind[RN_VK_MAX_BINDINGS], counts[RN_VK_MAX_BINDINGS], ndesc = 0;
    uint32_t tgMask = 0;
    NSString *err = rn_collect_compute_bindings(&kinfo, vbinds, vsds, vmi, vkind, counts, &ndesc, &tgMask);
    assert(!err && ndesc == 2 && tgMask == ((1u << 0) | (1u << 3)));
    assert(counts[0] == 1 && counts[1] == 1);
    assert(vbinds[0].binding == 0 && vbinds[0].kind == RN_VK_BUFFER && vmi[0] == 0 && vkind[0] == RN_AIR_BUFFER);
    assert(vbinds[1].binding == 32 && vbinds[1].kind == RN_VK_SAMPLED_IMAGE && vmi[1] == 0 && vkind[1] == (RN_AIR_NULL_TEXTURE | (1u << 8)));

    kinfo.bindings[1].metal_index = RN_MTL_MAX_THREADGROUP;
    assert(rn_collect_compute_bindings(&kinfo, vbinds, vsds, vmi, vkind, counts, &ndesc, &tgMask) != nil);
}

static void test_tier1_metal_features(void) {
    // 1. Expanded MTLPixelFormat mapping (Snorm, Int/Uint, packed, HDR, sRGB, BC1-BC7, X32_Stencil8).
    const MTLPixelFormat formats[] = {
        MTLPixelFormatR8Snorm, MTLPixelFormatRG8Snorm, MTLPixelFormatRGBA8Snorm,
        MTLPixelFormatR16Snorm, MTLPixelFormatRG16Snorm, MTLPixelFormatRGBA16Snorm,
        MTLPixelFormatR8Unorm_sRGB, MTLPixelFormatRG8Unorm_sRGB,
        MTLPixelFormatR8Uint, MTLPixelFormatR8Sint, MTLPixelFormatRG8Uint, MTLPixelFormatRG8Sint,
        MTLPixelFormatRGBA8Sint, MTLPixelFormatR16Uint, MTLPixelFormatR16Sint,
        MTLPixelFormatRG16Uint, MTLPixelFormatRG16Sint, MTLPixelFormatRGBA16Uint, MTLPixelFormatRGBA16Sint,
        MTLPixelFormatRG32Uint, MTLPixelFormatRG32Sint, MTLPixelFormatRGBA32Uint, MTLPixelFormatRGBA32Sint,
        MTLPixelFormatRGB10A2Uint, MTLPixelFormatB5G6R5Unorm, MTLPixelFormatA1BGR5Unorm,
        MTLPixelFormatABGR4Unorm, MTLPixelFormatBGR5A1Unorm, MTLPixelFormatRG11B10Float, MTLPixelFormatRGB9E5Float,
        MTLPixelFormatBC1_RGBA, MTLPixelFormatBC1_RGBA_sRGB, MTLPixelFormatBC2_RGBA, MTLPixelFormatBC2_RGBA_sRGB,
        MTLPixelFormatBC3_RGBA, MTLPixelFormatBC3_RGBA_sRGB, MTLPixelFormatBC4_RUnorm, MTLPixelFormatBC4_RSnorm,
        MTLPixelFormatBC5_RGUnorm, MTLPixelFormatBC5_RGSnorm, MTLPixelFormatBC6H_RGBFloat, MTLPixelFormatBC6H_RGBUfloat,
        MTLPixelFormatBC7_RGBAUnorm, MTLPixelFormatBC7_RGBAUnorm_sRGB, MTLPixelFormatX32_Stencil8
    };
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        const int vkFmt = rn_vk_format_of(formats[i]);
        assert(vkFmt != 0 && rn_vk_format_texel_bytes(vkFmt) > 0 && rn_vk_format_block_dim(vkFmt) > 0);
    }

    // 2. SPIR-V vertex integer input location detection + vertex format mapping.
    // Loc 0: Input vec4 float; Loc 1: Input uvec4 uint; Loc 2: Input ivec2 int; Loc 3: Input scalar uint.
    const uint32_t vsSpv[] = {
        0x07230203u, 0x00010000u, 0u, 20u, 0u,
        (4u << 16) | 71u, 11u, 30u, 0u, // Location 0
        (4u << 16) | 71u, 12u, 30u, 1u, // Location 1
        (4u << 16) | 71u, 13u, 30u, 2u, // Location 2
        (4u << 16) | 71u, 14u, 30u, 3u, // Location 3
        (3u << 16) | 22u, 1u, 32u,      // %1 = float
        (4u << 16) | 21u, 2u, 32u, 0u,  // %2 = uint
        (4u << 16) | 21u, 3u, 32u, 1u,  // %3 = int
        (4u << 16) | 23u, 4u, 1u, 4u,   // %4 = vec4 float
        (4u << 16) | 23u, 5u, 2u, 4u,   // %5 = uvec4
        (4u << 16) | 23u, 6u, 3u, 2u,   // %6 = ivec2
        (4u << 16) | 32u, 7u, 1u, 4u,   // %7 = ptr Input vec4
        (4u << 16) | 32u, 8u, 1u, 5u,   // %8 = ptr Input uvec4
        (4u << 16) | 32u, 9u, 1u, 6u,   // %9 = ptr Input ivec2
        (4u << 16) | 32u, 10u, 1u, 2u,  // %10 = ptr Input uint
        (4u << 16) | 59u, 7u, 11u, 1u,  // var loc 0
        (4u << 16) | 59u, 8u, 12u, 1u,  // var loc 1
        (4u << 16) | 59u, 9u, 13u, 1u,  // var loc 2
        (4u << 16) | 59u, 10u, 14u, 1u  // var loc 3
    };
    const uint32_t intMask = rn_air_spirv_vertex_int_locations(vsSpv, sizeof(vsSpv));
    assert(intMask == ((1u << 1) | (1u << 2) | (1u << 3)));
    assert(rn_vk_vertex_format(MTLVertexFormatUChar4, 0) == 39);
    assert(rn_vk_vertex_format(MTLVertexFormatUChar4, 1) == 41);
    assert(rn_vk_vertex_format(MTLVertexFormatShort2, 0) == 80);
    assert(rn_vk_vertex_format(MTLVertexFormatShort2, 1) == 82);
    assert(rn_vk_vertex_format(MTLVertexFormatUShort, 1) == 74);
    assert(rn_vk_vertex_format(MTLVertexFormatInt1010102Normalized, 0) == 65);
    assert(rn_vk_vertex_format(MTLVertexFormatUInt1010102Normalized, 0) == 64);

    // 3. SPIR-V OpName extraction + pipeline reflection (standard Metal and GLCoreIR naming).
    // "my_ubo\0\0" -> 0x755f796d, 0x00006f62 (little endian)
    const uint32_t reflSpv[] = {
        0x07230203u, 0x00010000u, 0u, 10u, 0u,
        (4u << 16) | 5u, 4u, 0x755f796du, 0x00006f62u, // OpName %4 "my_ubo"
        (4u << 16) | 71u, 4u, 34u, 0u, // DescriptorSet 0
        (4u << 16) | 71u, 4u, 33u, 0u, // Binding 0
        (4u << 16) | 59u, 3u, 4u, 12u  // OpVariable StorageBuffer %4
    };
    char spvName[64] = "";
    assert(rn_air_spirv_binding_name(reflSpv, sizeof(reflSpv), 0, 0, spvName, sizeof(spvName)) == 1);
    assert(strcmp(spvName, "my_ubo") == 0);
    rn_air_kernel_info rinfo;
    memset(&rinfo, 0, sizeof(rinfo));
    rinfo.binding_count = 4;
    rinfo.bindings[0] = (rn_air_binding){.metal_index = 0, .binding = 0, .writable = 0, .kind = RN_AIR_BUFFER};
    rinfo.bindings[1] = (rn_air_binding){.metal_index = 18, .binding = 18, .writable = 0, .kind = RN_AIR_BUFFER};
    rinfo.bindings[2] = (rn_air_binding){.metal_index = 2, .binding = 34, .writable = 0, .kind = RN_AIR_TEXTURE, .dim = 1};
    rinfo.bindings[3] = (rn_air_binding){.metal_index = 1, .binding = 161, .writable = 0, .kind = RN_AIR_SAMPLER};

    NSArray<RedNaviMTLBinding *> *mtlBindings = rn_build_reflection_bindings(0, NO, &rinfo, reflSpv, sizeof(reflSpv));
    assert(mtlBindings.count == 4);
    assert([mtlBindings[0] isKindOfClass:[MTLArgument class]] && [mtlBindings[0] conformsToProtocol:@protocol(MTLBinding)]);
    assert([mtlBindings[0].name isEqualToString:@"my_ubo"] && mtlBindings[0].index == 0);
    assert([mtlBindings[2].name isEqualToString:@"vs_tex_2"] && mtlBindings[2].textureType == MTLTextureType2D);
    assert([mtlBindings[3].name isEqualToString:@"vs_smp_1"] && mtlBindings[3].index == 1);

    NSArray<RedNaviMTLBinding *> *glBindings = rn_build_reflection_bindings(0, YES, &rinfo, reflSpv, sizeof(reflSpv));
    assert(glBindings.count == 4);
    assert([glBindings[0].name isEqualToString:@"vs_uniform_buffer"]);
    assert([glBindings[1].name isEqualToString:@"vs_ubo_0"] && glBindings[1].index == 18);
    assert([glBindings[2].name isEqualToString:@"vs_tex_2"]);
    assert([glBindings[3].name isEqualToString:@"vs_smp_1"]);

    RedNaviMTLRenderPipelineReflection *rr = [RedNaviMTLRenderPipelineReflection new];
    rr->vertex_ = glBindings;
    rr->fragment_ = @[];
    assert([rr isKindOfClass:[MTLRenderPipelineReflection class]] && rr.vertexBindings.count == 4 && rr.vertexArguments.count == 4);
    RedNaviMTLComputePipelineReflection *cr = [RedNaviMTLComputePipelineReflection new];
    cr->bindings_ = mtlBindings;
    assert([cr isKindOfClass:[MTLComputePipelineReflection class]] && cr.bindings.count == 4 && cr.arguments.count == 4);

    // 4. Sparse color attachments in renderCommandEncoderWithDescriptor:.
    RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:nil executionQueue:nil handlers:nil];
    RedNaviMTLTexture *t2 = [RedNaviMTLTexture new];
    t2->w = 16; t2->h = 16; t2->d = 1; t2->levels = 1; t2->samples = 1; t2->ttype = MTLTextureType2D; t2->pf = MTLPixelFormatRGBA8Unorm; t2->texel = 4; t2->blockDim = 1;
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[2].texture = (id<MTLTexture>)t2;
    rpd.colorAttachments[2].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[2].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    assert(enc != nil);
    [enc endEncoding];
    RNRenderPass *recordedPass = cb->records.lastObject;
    assert(recordedPass && recordedPass->nt == 3 && recordedPass->tex[0] == nil && recordedPass->tex[1] == nil && recordedPass->tex[2] == t2);

    // 5. Encoder supports up to RN_MTL_MAX_TEXTURES (64) texture slots.
    RedNaviMTLRenderCommandEncoder *re = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:recordedPass];
    RedNaviMTLRenderPipelineState *pso = [RedNaviMTLRenderPipelineState new];
    [re setRenderPipelineState:(id<MTLRenderPipelineState>)pso];
    [re setFragmentTexture:(id<MTLTexture>)t2 atIndex:63];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    RNDraw *lastDraw = recordedPass->draws.lastObject;
    assert(lastDraw && lastDraw->texs[1][63] == t2);

    // 6. Block-compressed texture allocatedSize and client-texture rejection.
    RedNaviMTLTexture *bcTex = [RedNaviMTLTexture new];
    bcTex->w = 10; bcTex->h = 6; bcTex->d = 1; bcTex->texel = 16; bcTex->blockDim = 4;
    assert(bcTex.allocatedSize == 3 * 2 * 16);
    assert(!rn_client_texture_fits(bcTex, 0, 48, 96));
}

static void test_dawn_events_and_async_compile(void) {
    // 1. Antigravity processes are admitted by default allowlist.
    assert(rn_gate_default_allowlist("Antigravity"));
    assert(rn_gate_default_allowlist("Antigravity Helper"));
    assert(rn_gate_default_allowlist("Antigravity Helper (GPU)"));

    // 2. Monotonic atomic signalValueAtLeast:.
    RedNaviMTLSharedEvent *ev = [[RedNaviMTLSharedEvent alloc] initLocalWithDevice:nil];
    assert(ev && ev.signaledValue == 0);
    [ev signalValueAtLeast:5];
    assert(ev.signaledValue == 5);
    [ev signalValueAtLeast:3];
    assert(ev.signaledValue == 5);
    [ev signalValueAtLeast:9];
    assert(ev.signaledValue == 9);

    // 3. Dawn/Graphite pattern: leading RNEventOp wait + GPU blit/render + trailing RNEventOp signals overlap cleanly.
    RedNaviMTLBuffer *srcBuf = [RedNaviMTLBuffer new], *dstBuf = [RedNaviMTLBuffer new];
    srcBuf->b = (rn_vk_buffer *)(uintptr_t)0x30; srcBuf->len = 4096;
    dstBuf->b = (rn_vk_buffer *)(uintptr_t)0x40; dstBuf->len = 4096;
    RNBlit *copyBlit = [RNBlit new];
    copyBlit->kind = 3; copyBlit->sb = srcBuf; copyBlit->db = dstBuf; copyBlit->soff = 0; copyBlit->doff = 0; copyBlit->size = 256;

    RNEventOp *waitOp = [RNEventOp new]; waitOp->event = ev; waitOp->value = 1; waitOp->wait = YES;
    RNEventOp *sig1 = [RNEventOp new]; sig1->event = ev; sig1->value = 2; sig1->wait = NO;
    RNEventOp *sig2 = [RNEventOp new]; sig2->event = ev; sig2->value = 3; sig2->wait = NO;

    RNFrameResources *f1 = rn_frame_resources(@[waitOp, copyBlit, sig1, sig2]);
    assert(f1 && f1->leadingWaits.count == 1 && f1->trailingSignals.count == 2);
    assert(f1->firstWorkIndex == 1 && f1->lastWorkIndex == 1);

    RNFrameResources *f2 = rn_frame_resources(@[copyBlit, sig1]);
    assert(f2 && f2->leadingWaits.count == 0 && f2->trailingSignals.count == 1);
    assert(f2->firstWorkIndex == 0 && f2->lastWorkIndex == 0);

    // Mid-stream events, leading signals, trailing waits, and event-only buffers stay synchronous.
    assert(!rn_frame_resources(@[sig1, copyBlit]));
    assert(!rn_frame_resources(@[copyBlit, sig1, copyBlit]));
    assert(!rn_frame_resources(@[copyBlit, waitOp]));
    assert(!rn_frame_resources(@[waitOp, sig1]));
    srcBuf->b = NULL; dstBuf->b = NULL;

    // 4. Async compilation queue executes off the calling thread.
    pthread_t caller = pthread_self();
    __block pthread_t worker = caller;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    RedNaviMTLLibrary *emptyLib = [RedNaviMTLLibrary new];
    [emptyLib newFunctionWithName:@"missing_fn" constantValues:nil completionHandler:^(id<MTLFunction> fn, NSError *err) {
        assert(fn == nil && err != nil);
        worker = pthread_self();
        dispatch_semaphore_signal(done);
    }];
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(!pthread_equal(caller, worker));
}

static void test_gate_policy(void) {
    // 1. Boot-arg parser token boundary and last-value-wins semantics.
    assert(rn_parse_boot_arg_gate(NULL) == -1);
    assert(rn_parse_boot_arg_gate("") == -1);
    assert(rn_parse_boot_arg_gate("rednavi_mtl_gate=0") == 0);
    assert(rn_parse_boot_arg_gate("foo=1 rednavi_mtl_gate=1 bar=2") == 1);
    assert(rn_parse_boot_arg_gate("xrednavi_mtl_gate=2") == -1);
    assert(rn_parse_boot_arg_gate("rednavi_mtl_gate=20") == -1);
    assert(rn_parse_boot_arg_gate("rednavi_mtl_gate=2 rednavi_mtl_gate=0") == 0);
    assert(rn_parse_boot_arg_gate("rednavi_mtl_gate=9") == -1);

    // 2. Fail-closed gate policy matrix.
    // rednavi-off overrides everything.
    assert(!rn_gate_eval(YES, YES, 2, YES, RN_SHARED_ON_EMPTY));
    // rednavi_mtl_gate=0 cannot be bypassed by RN_METAL_COMPUTE or allowlist.
    assert(!rn_gate_eval(NO, YES, 0, YES, RN_SHARED_ON_LISTED));
    // rednavi_mtl_gate=2 admits unconditionally (unless rednavi-off).
    assert(rn_gate_eval(NO, NO, 2, NO, RN_SHARED_ON_MISSING));
    // rednavi_mtl_gate=1 admits allowlist and explicitly listed rednavi-on, not arbitrary EPERM/empty/unlisted.
    assert(rn_gate_eval(NO, NO, 1, YES, RN_SHARED_ON_DENIED));
    assert(rn_gate_eval(NO, NO, 1, NO, RN_SHARED_ON_LISTED));
    assert(!rn_gate_eval(NO, NO, 1, NO, RN_SHARED_ON_EMPTY));
    assert(!rn_gate_eval(NO, NO, 1, NO, RN_SHARED_ON_UNLISTED));
    assert(!rn_gate_eval(NO, NO, 1, NO, RN_SHARED_ON_DENIED));
    assert(!rn_gate_eval(NO, NO, 1, NO, RN_SHARED_ON_MISSING));
    // RN_METAL_COMPUTE admits unless rednavi-off or gate=0.
    assert(rn_gate_eval(NO, YES, 1, NO, RN_SHARED_ON_MISSING));
    assert(rn_gate_eval(NO, YES, -1, NO, RN_SHARED_ON_MISSING));
    // Default (no boot-arg): allowlist admitted; EPERM/ENOENT fail CLOSED for non-allowlisted processes.
    assert(rn_gate_eval(NO, NO, -1, YES, RN_SHARED_ON_DENIED));
    assert(rn_gate_eval(NO, NO, -1, YES, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_DENIED));
    assert(!rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_UNLISTED));
    assert(rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_LISTED));
    assert(rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_EMPTY));

    // 3. Single-source allowlist: bundle file is authoritative when openable, compiled fallback when missing.
    char tmpPath[128];
    snprintf(tmpPath, sizeof(tmpPath), "/tmp/rednavi_allowlist_test_%d.txt", getpid());
    FILE *tf = fopen(tmpPath, "w");
    assert(tf != NULL);
    fputs("# test allowlist\nCustomOnlyApp\n", tf);
    fclose(tf);
    assert(rn_gate_allowlist_lookup("CustomOnlyApp", tmpPath));
    assert(!rn_gate_allowlist_lookup("WindowServer", tmpPath));
    unlink(tmpPath);

    assert(rn_gate_allowlist_lookup("WindowServer", "/nonexistent/rednavi/allowlist.txt"));
    assert(rn_gate_allowlist_lookup("Antigravity", "/nonexistent/rednavi/allowlist.txt"));
    assert(!rn_gate_allowlist_lookup("ArbitraryDaemon", "/nonexistent/rednavi/allowlist.txt"));
}

static unsigned g_stub_opener_calls = 0;
static rn_vk *rn_test_stub_vk_opener(void) {
    g_stub_opener_calls++;
    return NULL;
}

static void test_vt_bridge_lazy_policy(void) {
    // 1. Vulkan video codec op bitmask -> RN_VDEC_MASK_* mapping.
    assert(rn_vt_codec_mask_from_vk_ops(0) == 0);
    assert(rn_vt_codec_mask_from_vk_ops(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) == RN_VDEC_MASK_H264);
    assert(rn_vt_codec_mask_from_vk_ops(VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) == RN_VDEC_MASK_HEVC);
    assert(rn_vt_codec_mask_from_vk_ops(VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) == RN_VDEC_MASK_VP9);
    assert(rn_vt_codec_mask_from_vk_ops(VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) == RN_VDEC_MASK_AV1);
    uint32_t allOps = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR |
                      VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR |
                      VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR |
                      VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR |
                      (1u << 31);
    assert(rn_vt_codec_mask_from_vk_ops(allOps) ==
           (RN_VDEC_MASK_H264 | RN_VDEC_MASK_HEVC | RN_VDEC_MASK_VP9 | RN_VDEC_MASK_AV1));

    // 2. Lazy VT bridge refuses empty ops or NULL opener without patching GOT slots.
    assert(rn_vt_bridge_install_lazy(0, "test", rn_test_stub_vk_opener) == 0);
    assert(rn_vt_bridge_install_lazy(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, "test", NULL) == 0);
    assert(g_stub_opener_calls == 0);
    assert(rn_vt_bridge_active() == 0);

    // 3. RN_VT_BRIDGE_DISABLE blocks lazy installation without invoking opener.
    const char *prev = getenv("RN_VT_BRIDGE_DISABLE");
    char *saved = prev ? strdup(prev) : NULL;
    setenv("RN_VT_BRIDGE_DISABLE", "1", 1);
    assert(rn_vt_bridge_install_lazy(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, "test", rn_test_stub_vk_opener) == 0);
    assert(g_stub_opener_calls == 0);
    assert(rn_vt_bridge_active() == 0);
    if (saved) {
        setenv("RN_VT_BRIDGE_DISABLE", saved, 1);
        free(saved);
    } else {
        unsetenv("RN_VT_BRIDGE_DISABLE");
    }
}

static void test_iosurface_alive_probe(void) {
    const bool prevDisabled = atomic_exchange(&g_surface_alive_disabled, false);
    assert(rn_iosurface_alive(0) == 0);
    assert(rn_iosurface_lookup_probe());
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @4,
        (__bridge NSString *)kIOSurfaceHeight: @4,
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    assert(surface != NULL);
    const uint32_t sid = (uint32_t)IOSurfaceGetID(surface);
    assert(sid != 0 && rn_iosurface_alive(sid) == 1);
    CFRelease(surface);
    assert(rn_iosurface_alive(sid) == 0);
    atomic_store(&g_surface_alive_disabled, true);
    assert(rn_iosurface_alive(sid) == 1);
    assert(!rn_iosurface_lookup_probe());
    atomic_store(&g_surface_alive_disabled, prevDisabled);
}

static void test_pso_cache_keys_and_lru(void) {
    rn_clear_pso_caches();
    unsetenv("RN_MTL_PSO_CACHE");
    unsetenv("RN_DUMP_SPV");
    unsetenv("RN_SPV_OVERRIDE_DIR");
    assert(rn_pso_cache_enabled());
    setenv("RN_MTL_PSO_CACHE", "0", 1);
    assert(!rn_pso_cache_enabled());
    unsetenv("RN_MTL_PSO_CACHE");
    setenv("RN_DUMP_SPV", "/tmp", 1);
    assert(!rn_pso_cache_enabled());
    unsetenv("RN_DUMP_SPV");

    const char bcBytesA[] = "AIR-BITCODE-A";
    const char bcBytesB[] = "AIR-BITCODE-B";
    RedNaviMTLFunction *vs1 = [RedNaviMTLFunction new];
    vs1->name = @"vert_main"; vs1->type = MTLFunctionTypeVertex;
    vs1->bitcode = [NSData dataWithBytes:bcBytesA length:sizeof(bcBytesA)];
    uint32_t fcVal1 = 1;
    vs1->fcs = @[@{@"index": @0, @"data": [NSData dataWithBytes:&fcVal1 length:4]}];

    RedNaviMTLFunction *vs2 = [RedNaviMTLFunction new];
    vs2->name = @"vert_main"; vs2->type = MTLFunctionTypeVertex;
    vs2->bitcode = [NSData dataWithBytes:bcBytesA length:sizeof(bcBytesA)];
    vs2->fcs = @[@{@"index": @0, @"data": [NSData dataWithBytes:&fcVal1 length:4]}];

    RedNaviMTLFunction *fs = [RedNaviMTLFunction new];
    fs->name = @"frag_main"; fs->type = MTLFunctionTypeFragment;
    fs->bitcode = [NSData dataWithBytes:bcBytesB length:sizeof(bcBytesB)];

    MTLRenderPipelineDescriptor *d1 = [MTLRenderPipelineDescriptor new];
    d1.label = @"AnimPass";
    d1.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    d1.colorAttachments[0].blendingEnabled = YES;
    d1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    d1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    d1.vertexDescriptor.attributes[0].format = MTLVertexFormatFloat4;
    d1.vertexDescriptor.attributes[0].offset = 0;
    d1.vertexDescriptor.attributes[0].bufferIndex = 0;
    d1.vertexDescriptor.layouts[0].stride = 16;

    MTLRenderPipelineDescriptor *d2 = [d1 copy];
    NSData *k1 = rn_render_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, d1, vs1, fs);
    NSData *k2 = rn_render_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, d2, vs2, fs);
    assert([k1 isEqualToData:k2]);

    // Changing label, blend, color format, vertex layout, or function constant yields a distinct key.
    MTLRenderPipelineDescriptor *dDiff = [d1 copy];
    dDiff.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    assert(![k1 isEqualToData:rn_render_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, dDiff, vs2, fs)]);
    dDiff = [d1 copy];
    dDiff.label = @"OtherPass";
    assert(![k1 isEqualToData:rn_render_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, dDiff, vs2, fs)]);
    uint32_t fcVal2 = 2;
    vs2->fcs = @[@{@"index": @0, @"data": [NSData dataWithBytes:&fcVal2 length:4]}];
    assert(![k1 isEqualToData:rn_render_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, d2, vs2, fs)]);
    vs2->fcs = @[@{@"index": @0, @"data": [NSData dataWithBytes:&fcVal1 length:4]}];

    // Store, lookup, reflection upgrade, and LRU eviction (cap = RN_MTL_RENDER_PSO_CACHE_CAP).
    RedNaviMTLRenderPipelineState *p1 = [RedNaviMTLRenderPipelineState new];
    rn_render_pso_cache_store(k1, p1);
    assert(rn_render_pso_cache_lookup(k1, NO) == p1);
    assert(rn_render_pso_cache_lookup(k1, YES) == nil); // upgrades cleanly when reflection is requested
    RedNaviMTLRenderPipelineState *p1Refl = [RedNaviMTLRenderPipelineState new];
    p1Refl->hasReflBindings = YES;
    rn_render_pso_cache_store(k1, p1Refl);
    assert(rn_render_pso_cache_lookup(k1, YES) == p1Refl);

    // Fill remaining slots and one more to evict the oldest unused entry, while p1Refl stays hot.
    NSMutableArray<NSData *> *extraKeys = [NSMutableArray new];
    for (unsigned i = 1; i <= RN_MTL_RENDER_PSO_CACHE_CAP; i++) {
        NSData *ek = [NSData dataWithBytes:&i length:sizeof(i)];
        RedNaviMTLRenderPipelineState *ep = [RedNaviMTLRenderPipelineState new];
        rn_render_pso_cache_store(ek, ep);
        [extraKeys addObject:ek];
        if (i == 1) (void)rn_render_pso_cache_lookup(k1, YES); // touch k1 so ek[0] becomes LRU
    }
    assert(rn_render_pso_cache_lookup(k1, YES) == p1Refl);
    assert(rn_render_pso_cache_lookup(extraKeys[0], NO) == nil);

    // Dead pipelines and null compute pipelines are never cached.
    RedNaviMTLRenderPipelineState *dead = [RedNaviMTLRenderPipelineState new];
    dead->dead = YES;
    NSData *deadKey = [NSData dataWithBytes:"dead" length:4];
    rn_render_pso_cache_store(deadKey, dead);
    assert(rn_render_pso_cache_lookup(deadKey, NO) == nil);

    NSData *ck1 = rn_compute_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, fs, @"CompPass", 256);
    RedNaviMTLComputePipelineState *cpEmpty = [RedNaviMTLComputePipelineState new];
    rn_compute_pso_cache_store(ck1, cpEmpty);
    assert(rn_compute_pso_cache_lookup(ck1, NO) == nil);
    RedNaviMTLComputePipelineState *cpOk = [RedNaviMTLComputePipelineState new];
    cpOk->c = (rn_vk_compute *)(uintptr_t)0x1;
    rn_compute_pso_cache_store(ck1, cpOk);
    assert(rn_compute_pso_cache_lookup(ck1, NO) == cpOk);
    cpOk->c = NULL;
    rn_clear_pso_caches();
}

int main(void) {
    alarm(15);
    @autoreleasepool {
        assert(rn_async_frames_enabled());
        test_callbacks();
        test_submitted();
        test_reservation();
        test_texture_idle_and_surface_reads();
        test_event_boundaries();
        test_iosurface_rows();
        test_swizzle_and_encoder_fixes();
        test_tier1_metal_features();
        test_dawn_events_and_async_compile();
        test_gate_policy();
        test_vt_bridge_lazy_policy();
        test_iosurface_alive_probe();
        test_pso_cache_keys_and_lru();
        puts("Metal callbacks, frame conflicts, event boundaries, 4K IOSurface damage, gate policy, lazy VT bridge, and IOSurface alive probe: PASS");
    }
    return 0;
}
