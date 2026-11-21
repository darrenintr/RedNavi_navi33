// Exercise the production Metal lifecycle and IOSurface copy helpers in a host
// process. The stub body controls queue acceptance without loading an ICD.
#import "../../RedNaviMTL/compute.m"
#include <assert.h>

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
    assert(!rn_frame_available([RNFrameResources new]));
    rn_frame_leave(first);
    assert(!rn_frame_available(writer) && rn_frame_available(reader) && rn_frame_available(staging));
    rn_frame_leave(second);
    assert(rn_frame_available(writer));
    rn_frame_enter(nil);
    assert(!rn_frame_available(first));
    rn_frame_leave(nil);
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
    unsigned vmi[RN_VK_MAX_BINDINGS], vkind[RN_VK_MAX_BINDINGS], ndesc = 0;
    uint32_t tgMask = 0;
    NSString *err = rn_collect_compute_bindings(&kinfo, vbinds, vsds, vmi, vkind, &ndesc, &tgMask);
    assert(!err && ndesc == 2 && tgMask == ((1u << 0) | (1u << 3)));
    assert(vbinds[0].binding == 0 && vbinds[0].kind == RN_VK_BUFFER && vmi[0] == 0 && vkind[0] == RN_AIR_BUFFER);
    assert(vbinds[1].binding == 32 && vbinds[1].kind == RN_VK_SAMPLED_IMAGE && vmi[1] == 0 && vkind[1] == (RN_AIR_NULL_TEXTURE | (1u << 8)));

    kinfo.bindings[1].metal_index = RN_MTL_MAX_THREADGROUP;
    assert(rn_collect_compute_bindings(&kinfo, vbinds, vsds, vmi, vkind, &ndesc, &tgMask) != nil);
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
        puts("Metal callbacks, frame conflicts, event boundaries, and 4K IOSurface damage: PASS");
    }
    return 0;
}
