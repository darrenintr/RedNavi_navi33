// Exercise the production Metal lifecycle and IOSurface copy helpers in a host
// process. The stub body controls queue acceptance without loading an ICD.
#import <IOSurface/IOSurface.h>
static kern_return_t rn_test_surface_lock(IOSurfaceRef, IOSurfaceLockOptions, uint32_t *);
static kern_return_t rn_test_surface_unlock(IOSurfaceRef, IOSurfaceLockOptions, uint32_t *);
#define RN_TEST_SCANOUT_BACKOFF 1
static _Atomic int rn_test_scanout_backoff;
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include "../../RedNaviMTL/rn_vk.h"
static _Thread_local const char *pipeTestSite;
static int pipe_test_dladdr(const void *addr, Dl_info *info) {
    if (!pipeTestSite) return dladdr(addr, info);
    info->dli_fname = !strcmp(pipeTestSite, "MetalContext5Flush") ? "SkyLight" : "CoreDisplay";
    info->dli_sname = pipeTestSite;
    return 1;
}
static kern_return_t pipe_test_io(io_connect_t, uint32_t, const void *, size_t, void *, size_t *);
static int pipe_test_copy(rn_vk_render_batch *, rn_vk_image *, uint32_t, int);
// A distinct batch token exercises the real binding cache without an ICD.
static unsigned testUploadCount;
static int test_batch_upload(rn_vk_render_batch *batch, const void *src, size_t len, size_t align,
                             rn_vk_buffer **buffer, uint64_t *offset) {
    if (batch != (rn_vk_render_batch *)&testUploadCount)
        return rn_vk_render_batch_upload(batch, src, len, align, buffer, offset);
    assert(align == 16 && src);
    *buffer = (rn_vk_buffer *)src;
    *offset = 16u * ++testUploadCount;
    return 1;
}
#define rn_vk_render_batch_upload test_batch_upload
#define dladdr pipe_test_dladdr
#define IOConnectCallStructMethod pipe_test_io
#define rn_vk_render_batch_scanout_ex pipe_test_copy
#define IOSurfaceLock rn_test_surface_lock
#define IOSurfaceUnlock rn_test_surface_unlock
#import "../../RedNaviMTL/compute.m"
#undef rn_vk_render_batch_upload
#undef dladdr
#undef IOConnectCallStructMethod
#undef rn_vk_render_batch_scanout_ex
#undef IOSurfaceLock
#undef IOSurfaceUnlock
#import <CoreVideo/CoreVideo.h>
#include "rn_cm_video_format.h"
#include "rn_vk_video_encode.h"
#include "metal_hazard_graph.h"
#include "metal_swiftshader_guard.h"
#include "../../mesa-bridge/test/vk_draw_spv.h"
#include "../../tools/rn_mtl_color_spv.h"
#include "../../tools/rn_mtl_perf.h"
#include <assert.h>
#include <spawn.h>
#include <sys/wait.h>
#include <vulkan/vulkan.h>

int rn_diag;
void rn_log(const char *format, ...) { (void)format; }
int rn_mtl_atlas_bench(id<MTLDevice> device);

// Only the importing test thread and its chosen surface see an error. Always
// release a real lock, including when simulating a failed publication.
static _Thread_local IOSurfaceRef failSurfaceLock, failSurfaceUnlock;
static IOSurfaceRef pipeFailWriteUnlock;
static kern_return_t rn_test_surface_lock(IOSurfaceRef s, IOSurfaceLockOptions options, uint32_t *seed) {
    return s == failSurfaceLock ? KERN_FAILURE : IOSurfaceLock(s, options, seed);
}
static kern_return_t rn_test_surface_unlock(IOSurfaceRef s, IOSurfaceLockOptions options, uint32_t *seed) {
    const kern_return_t rc = IOSurfaceUnlock(s, options, seed);
    return s == failSurfaceUnlock || (s == pipeFailWriteUnlock && options == 0) ? KERN_FAILURE : rc;
}

@interface RNHostCommand : RedNaviMTLCommandBuffer {
@public
    dispatch_semaphore_t runnable, finish;
    BOOL reject;
    BOOL allowFrame;
}
@end

@implementation RNHostCommand
- (BOOL)commitBodyWithFrame:(RNFrameResources *)frame {
    assert((allowFrame || !frame) && self->st == MTLCommandBufferStatusCommitted);
    if (runnable) dispatch_semaphore_wait(runnable, DISPATCH_TIME_FOREVER);
    if (reject) [self fail:@"mock rejected the submission"];
    else {
        [self publishScheduled];
        if (finish) dispatch_semaphore_wait(finish, DISPATCH_TIME_FOREVER);
    }
    return NO;
}
@end

#if __has_include(<Metal/MTL4CommandQueue.h>)
@interface RNHostRenderPipelineDevice : NSObject {
@public
    NSUInteger compileCount;
    MTLRenderPipelineDescriptor *lastDescriptor;
}
@end

@implementation RNHostRenderPipelineDevice
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error {
    (void)error;
    compileCount++;
    lastDescriptor = [descriptor copy];
    RedNaviMTLRenderPipelineState *state = [RedNaviMTLRenderPipelineState new];
    state->dev = (id)self;
    return (id)state;
}
@end

static void test_metal4_pass_pipeline_formats(void) {
    RNHostRenderPipelineDevice *device = [RNHostRenderPipelineDevice new];
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> base = [device newRenderPipelineStateWithDescriptor:descriptor error:NULL];
    RedNaviMTLRenderPipelineReflection *reflection = [RedNaviMTLRenderPipelineReflection new];
    reflection->vertex_ = @[[RedNaviMTLBinding new]];
    RNMetal4RenderPipeline *pipeline = [[RNMetal4RenderPipeline alloc] initWithTemplate:descriptor state:base
        reflection:reflection inheritsColorMapping:NO];
    assert([pipeline stateForDepthFormat:MTLPixelFormatInvalid stencilFormat:MTLPixelFormatInvalid error:NULL] == base);

    id<MTLRenderPipelineState> depth = [pipeline stateForDepthFormat:MTLPixelFormatDepth32Float
                                                     stencilFormat:MTLPixelFormatInvalid error:NULL];
    assert(depth && depth != base);
    assert(device->lastDescriptor.depthAttachmentPixelFormat == MTLPixelFormatDepth32Float);
    assert(device->lastDescriptor.stencilAttachmentPixelFormat == MTLPixelFormatInvalid);
    assert([pipeline stateForDepthFormat:MTLPixelFormatDepth32Float stencilFormat:MTLPixelFormatInvalid error:NULL] == depth);

    const MTLPixelFormat combined = MTLPixelFormatDepth32Float_Stencil8;
    id<MTLRenderPipelineState> depthStencil = [pipeline stateForDepthFormat:combined stencilFormat:combined error:NULL];
    assert(depthStencil && depthStencil != depth && device->compileCount == 3);
    assert(device->lastDescriptor.depthAttachmentPixelFormat == combined);
    assert(device->lastDescriptor.stencilAttachmentPixelFormat == combined);
    assert(device->lastDescriptor.colorAttachments[0].pixelFormat == MTLPixelFormatRGBA8Unorm);
    assert(descriptor.depthAttachmentPixelFormat == MTLPixelFormatInvalid);
    assert(pipeline.reflection == reflection && pipeline.reflection.vertexBindings.count == 1);

    // The ordinary encoder accepts the same pipeline object and records the
    // attachment-specific legacy state rather than the Metal 4 wrapper.
    RNRenderPass *pass = [RNRenderPass new];
    pass->depthTexture = [RedNaviMTLTexture new];
    pass->depthTexture->pf = combined;
    pass->hasDepthAttachment = pass->hasStencilAttachment = YES;
    RedNaviMTLCommandBuffer *command = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:(id)device
                                                               executionQueue:nil handlers:nil];
    RedNaviMTLRenderCommandEncoder *encoder = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:command pass:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    assert(pass->drawCount == 1 && (id)pass->draws[0].pso == depthStencil && device->compileCount == 3);
    puts("Metal 4 depth/stencil pass pipeline variants: PASS");
}

static void expect_metal4_rejection(void (^call)(void)) {
    @try {
        call();
        abort();
    } @catch (NSException *exception) {
        assert([exception.name isEqualToString:NSInvalidArgumentException]);
    }
}

static void test_metal4_recording(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:@"test allocator"];
    RNMetal4CommandBuffer *first = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RNMetal4CommandBuffer *second = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RNMetal4Queue *queue = [[RNMetal4Queue alloc] initWithDevice:device label:@"test queue" feedbackQueue:nil];
    id<MTL4CommandBuffer> batch[] = {first, second};

    [first beginCommandBufferWithAllocator:allocator];
    expect_metal4_rejection(^{ [second beginCommandBufferWithAllocator:allocator]; });
    expect_metal4_rejection(^{ [allocator reset]; });

    RNHostCommand *firstBackend = [[RNHostCommand alloc] initWithQueue:nil device:device executionQueue:nil handlers:nil];
    firstBackend->finish = dispatch_semaphore_create(0);
    first->recording->commands = firstBackend;
    id<MTL4ComputeCommandEncoder> encoder = [first computeCommandEncoder];
    RedNaviMTLBuffer *buffer = [RedNaviMTLBuffer new];
    buffer->dev = device;
    buffer->len = 128;
    RNMetal4ResidencySet *commandSet = [[RNMetal4ResidencySet alloc] initWithDevice:device label:nil capacity:1];
    [commandSet addAllocation:(id)buffer];
    assert(commandSet.allocatedSize == 0 && commandSet.allocationCount == 1);
    [commandSet commit];
    assert(commandSet.allocatedSize == 128 && [commandSet containsAllocation:(id)buffer]);
    [first useResidencySet:commandSet];
    RNMetal4ResidencySet *queueSet = [[RNMetal4ResidencySet alloc] initWithDevice:device label:nil capacity:1];
    RedNaviMTLBuffer *queueBuffer = [RedNaviMTLBuffer new];
    queueBuffer->dev = device;
    queueBuffer->len = 64;
    [queueSet addAllocation:(id)queueBuffer];
    [queueSet commit];
    [queue addResidencySet:queueSet];
    assert(encoder.commandBuffer == first);
    expect_metal4_rejection(^{ [first endCommandBuffer]; });
    expect_metal4_rejection(^{ [encoder fillBuffer:(id)buffer range:NSMakeRange(NSUIntegerMax, 8) value:1]; });
    assert(firstBackend->records.count == 0);
    [encoder fillBuffer:(id)buffer range:NSMakeRange(4, 8) value:0xa5];
    RNBlit *fill = firstBackend->records.firstObject;
    assert(fill->db == buffer && fill->doff == 4 && fill->size == 8 && fill->value == 0xa5);
    MTLIndirectCommandBufferDescriptor *icbDesc = [MTLIndirectCommandBufferDescriptor new];
    icbDesc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    icbDesc.inheritBuffers = icbDesc.inheritPipelineState = YES;
    RedNaviMTLIndirectCommandBuffer *icb = [[RedNaviMTLIndirectCommandBuffer alloc]
        initWithDevice:device descriptor:icbDesc size:3 options:0];
    [[icb indirectComputeCommandAtIndex:0] concurrentDispatchThreadgroups:MTLSizeMake(5, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder copyIndirectCommandBuffer:icb sourceRange:NSMakeRange(0, 1) destination:icb destinationIndex:2];
    [encoder resetCommandsInBuffer:icb withRange:NSMakeRange(0, 1)];
    [encoder optimizeIndirectCommandBuffer:icb withRange:NSMakeRange(2, 1)];
    assert(firstBackend->records.count == 4 && encoder.stages == MTLStageBlit);
    assert([icb snapshot:NSMakeRange(2, 1)].firstObject == NSNull.null);
    for (NSUInteger i = 1; i <= 3; ++i) [(RNICBBlit *)firstBackend->records[i] run];
    NSArray *slots = [icb snapshot:NSMakeRange(0, 3)];
    assert(slots[0] == NSNull.null && ((RNICBCommand *)slots[2])->state.grid.width == 5);
    [encoder endEncoding];
    assert(encoder.commandBuffer == nil);
    expect_metal4_rejection(^{ [encoder fillBuffer:(id)buffer range:NSMakeRange(0, 8) value:1]; });
    [first endCommandBuffer];
    [second beginCommandBufferWithAllocator:allocator];
    expect_metal4_rejection(^{
        id<MTL4CommandBuffer> unfinished[] = {first, second};
        [queue commit:unfinished count:2];
    });
    assert(first->recording && second->recording); // A rejected batch consumes nothing.

    RNHostCommand *secondBackend = [[RNHostCommand alloc] initWithQueue:nil device:device executionQueue:nil handlers:nil];
    dispatch_semaphore_t completed = dispatch_semaphore_create(0);
    [secondBackend addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        assert(cb.status == MTLCommandBufferStatusCompleted && firstBackend.status == MTLCommandBufferStatusCompleted);
        dispatch_semaphore_signal(completed);
    }];
    second->recording->commands = secondBackend;
    [second endCommandBuffer];
    expect_metal4_rejection(^{
        id<MTL4CommandBuffer> duplicate[] = {first, first};
        [queue commit:duplicate count:2];
    });
    [queue commit:batch count:2];
    assert(!first->recording && !second->recording);
    assert(secondBackend.status == MTLCommandBufferStatusNotEnqueued);
    [queue removeResidencySet:queueSet];
    [commandSet removeAllAllocations];
    [commandSet commit];
    assert(!commandSet.allocatedSize && !commandSet.allocationCount);
    assert(firstBackend->residencySnapshots.count == 2 &&
           [firstBackend->residencySnapshots containsObject:@[buffer]] && [firstBackend->residencySnapshots containsObject:@[queueBuffer]]);
    assert(secondBackend->residencySnapshots.count == 1 && [secondBackend->residencySnapshots.firstObject isEqual:@[queueBuffer]]);
    expect_metal4_rejection(^{ [allocator reset]; });
    dispatch_semaphore_signal(firstBackend->finish);
    assert(!dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    puts("Metal 4 recording lifecycle and ordered submission: PASS");
}

static void test_metal4_compute_bindings(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RNMetal4ArgumentTable *table = [[RNMetal4ArgumentTable alloc] initWithDevice:device bufferCount:2 textureCount:1
        samplerCount:1 maxAttributeStride:0 label:nil];
    RedNaviMTLBuffer *input = [RedNaviMTLBuffer new], *output = [RedNaviMTLBuffer new];
    input->dev = output->dev = device;
    input->len = output->len = 512;
    assert(rn_mtl4_publish_address(input, 0x1000) == 0x1000);
    assert(rn_mtl4_publish_address(output, 0x4000) == 0x4000);
    expect_metal4_rejection(^{ [table setAddress:0x1200 atIndex:0]; });
    expect_metal4_rejection(^{ [table setAddress:0x1000 atIndex:2]; });
    NSUInteger offset = 0;
    assert(!rn_mtl4_resolve_address((id)[NSObject new], 0x1000, &offset));

    RedNaviMTLComputePipelineState *pipeline = [RedNaviMTLComputePipelineState new];
    pipeline->dev = device;
    pipeline->nbind = 4;
    pipeline->kind[0] = pipeline->kind[1] = RN_VK_BUFFER;
    pipeline->metalIndex[1] = 1;
    pipeline->kind[2] = RN_VK_SAMPLED_IMAGE;
    pipeline->kind[3] = RN_VK_SAMPLER;
    RedNaviMTLTexture *texture = [RedNaviMTLTexture new];
    RedNaviMTLSamplerState *sampler = [RedNaviMTLSamplerState new];
    texture->dev = sampler->dev = device;
    MTLResourceID textureID = rn_mtl4_publish_resource(device, texture, &texture->publishedResourceID);
    MTLResourceID samplerID = rn_mtl4_publish_resource(device, sampler, &sampler->publishedResourceID);
    expect_metal4_rejection(^{ [table setTexture:samplerID atIndex:0]; });
    [table setTexture:textureID atIndex:0];
    [table setSamplerState:samplerID atIndex:0];
    [commands beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:(id)pipeline];
    [encoder setArgumentTable:table];
    const MTLSize one = MTLSizeMake(1, 1, 1);
    expect_metal4_rejection(^{ [encoder dispatchThreads:one threadsPerThreadgroup:one]; });
    [table setAddress:0x1100 atIndex:0];
    [table setAddress:0x4000 atIndex:1];
    [encoder dispatchThreads:one threadsPerThreadgroup:one];
    [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    [table setAddress:0x4100 atIndex:1];
    [encoder dispatchThreadgroupsWithIndirectBuffer:0x1004 threadsPerThreadgroup:one];
    [table setAddress:0 atIndex:0];
    assert(encoder.stages == MTLStageDispatch);
    [encoder endEncoding];
    [commands endCommandBuffer];

    NSArray *records = commands->recording->commands->records;
    assert(records.count == 3);
    RNDispatch *first = records[0], *second = records[2];
    RNFenceOp *barrier = records[1];
    assert(barrier->barrierOnly && !barrier->ticket);
    assert(first->bufs[0] == input && first->offs[0] == 256);
    assert(first->bufs[1] == output && first->offs[1] == 0);
    assert(first->texs[0] == texture && first->samps[0] == sampler);
    assert(second->bufs[1] == output && second->offs[1] == 256);
    assert(second->indirect == input && second->offset == 4);
    [input markCallerMemoryGone];
    assert(!rn_mtl4_resolve_address(device, 0x1100, &offset));
    assert(!rn_mtl4_publish_address(input, 0x1000));
    RedNaviMTLBuffer *replacement = [RedNaviMTLBuffer new];
    replacement->dev = device;
    replacement->len = 512;
    assert(rn_mtl4_publish_address(replacement, 0x1000) == 0x1000);
    rn_mtl4_remove_address(input);
    assert(rn_mtl4_resolve_address(device, 0x1100, &offset) == replacement && offset == 256);
    puts("Metal 4 address ranges and dispatch binding snapshots: PASS");
}

static void test_metal4_required_threadgroup(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RedNaviMTLComputePipelineState *pipeline = [RedNaviMTLComputePipelineState new];
    pipeline->dev = device;
    const MTLSize required = MTLSizeMake(4, 2, 1), wrong = MTLSizeMake(2, 4, 1);
    const MTLSize one = MTLSizeMake(1, 1, 1);
    assert([pipeline requiredThreadsPerThreadgroup].width == 0 && ![pipeline reflection]);
    pipeline->requiredThreads_ = required;
    assert([pipeline requiredThreadsPerThreadgroup].height == required.height);
    assert(rn_threadgroup_fits(required, 8) && !rn_threadgroup_fits(required, 7));
    assert(!rn_threadgroup_fits(MTLSizeMake(1, 0, 1), 1024));

    RedNaviMTLFunction *function = [RedNaviMTLFunction new];
    function->name = @"kernel";
    NSData *plain = rn_compute_pso_cache_key(device, NULL, function, nil, 8, required, NO, NO);
    NSData *reflected = rn_compute_pso_cache_key(device, NULL, function, nil, 8, required, YES, NO);
    NSData *different = rn_compute_pso_cache_key(device, NULL, function, nil, 8, wrong, NO, NO);
    assert(![plain isEqual:reflected] && ![plain isEqual:different]);

    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RedNaviMTLBuffer *indirect = [RedNaviMTLBuffer new];
    indirect->dev = device;
    indirect->len = sizeof(MTLDispatchThreadgroupsIndirectArguments);
    assert(rn_mtl4_publish_address(indirect, 0x6000) == 0x6000);
    [commands beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:(id)pipeline];
    expect_metal4_rejection(^{ [encoder dispatchThreads:one threadsPerThreadgroup:wrong]; });
    expect_metal4_rejection(^{ [encoder dispatchThreadgroups:one threadsPerThreadgroup:wrong]; });
    expect_metal4_rejection(^{ [encoder dispatchThreadgroupsWithIndirectBuffer:0x6000 threadsPerThreadgroup:wrong]; });
    assert(encoder.stages == 0 && commands->recording->commands->records.count == 0);
    [encoder dispatchThreads:MTLSizeMake(7, 2, 1) threadsPerThreadgroup:required];
    [encoder dispatchThreadgroups:one threadsPerThreadgroup:required];
    [encoder dispatchThreadgroupsWithIndirectBuffer:0x6000 threadsPerThreadgroup:required];
    [encoder endEncoding];
    [commands endCommandBuffer];
    NSArray<RNDispatch *> *records = (id)commands->recording->commands->records;
    assert(records.count == 3 && records[0]->threads.width == 7 && records[1]->threads.width == 4);
    assert(records[2]->indirect == indirect && records[2]->tpt.height == required.height);
    puts("Metal 4 required threadgroup shape and pipeline cache key: PASS");
}

static void test_metal4_texture_view_pool(void) {
    id<MTLDevice> device = (id)[NSObject new], otherDevice = (id)[NSObject new];
    RNMetal4ArgumentTable *table = [[RNMetal4ArgumentTable alloc] initWithDevice:device bufferCount:0 textureCount:3
        samplerCount:0 maxAttributeStride:0 label:nil];
    MTLResourceID base;
    @autoreleasepool {
        RNMetal4TextureViewPool *pool = [[RNMetal4TextureViewPool alloc] initWithDevice:device count:4 label:@"views"];
        RNMetal4TextureViewPool *other = [[RNMetal4TextureViewPool alloc] initWithDevice:otherDevice count:4 label:nil];
        assert(pool.resourceViewCount == 4 && [pool.label isEqualToString:@"views"]);
        base = pool.baseResourceID;
        const MTLResourceID second = {base._impl + 1}, third = {base._impl + 2};
        assert(base._impl != other.baseResourceID._impl);
        RedNaviMTLTexture *first = [RedNaviMTLTexture new], *replacement = [RedNaviMTLTexture new];
        first->dev = replacement->dev = device;
        expect_metal4_rejection(^{ [table setTexture:other.baseResourceID atIndex:0]; });
        expect_metal4_rejection(^{ [pool setTextureView:(id)first atIndex:4]; });
        expect_metal4_rejection(^{ [other setTextureView:(id)first atIndex:0]; });
        [table setTexture:base atIndex:0];
        [table setTexture:second atIndex:1];
        [table setTexture:third atIndex:2];
        RNMetal4BindingSnapshot empty = {0}, before = {0}, after = {0};
        rn_mtl4_snapshot_bindings(table, &empty);
        assert(!empty.textures[0]);
        assert([pool setTextureView:(id)first atIndex:0]._impl == base._impl);
        assert([pool setTextureView:(id)replacement atIndex:1]._impl == second._impl);
        rn_mtl4_snapshot_bindings(table, &before);
        assert(before.textures[0] == first && before.textures[1] == replacement);
        assert([pool copyResourceViewsFromPool:pool sourceRange:NSMakeRange(0, 2) destinationIndex:1]._impl == second._impl);
        assert([pool setTextureView:(id)replacement atIndex:0]._impl == base._impl);
        rn_mtl4_snapshot_bindings(table, &after);
        assert(before.textures[0] == first && before.textures[1] == replacement);
        assert(after.textures[0] == replacement && after.textures[1] == first && after.textures[2] == replacement);
        expect_metal4_rejection(^{ [pool copyResourceViewsFromPool:pool sourceRange:NSMakeRange(3, NSUIntegerMax) destinationIndex:0]; });
        [pool copyResourceViewsFromPool:pool sourceRange:NSMakeRange(3, 1) destinationIndex:2];
        RNMetal4BindingSnapshot cleared = {0};
        rn_mtl4_snapshot_bindings(table, &cleared);
        assert(!cleared.textures[2]);
    }
    RNMetal4BindingSnapshot retired = {0};
    rn_mtl4_snapshot_bindings(table, &retired);
    assert(!retired.textures[0] && !retired.textures[1]);
    expect_metal4_rejection(^{ [table setTexture:base atIndex:0]; });
    puts("Metal 4 texture pool slot updates, overlapping copies and snapshots: PASS");
}

static void test_metal4_texture_blits(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RedNaviMTLBuffer *buffer = [RedNaviMTLBuffer new];
    buffer->dev = device;
    buffer->len = 4096;
    RedNaviMTLTexture *source = [RedNaviMTLTexture new], *destination = [RedNaviMTLTexture new];
    for (RedNaviMTLTexture *texture in @[source, destination]) {
        texture->dev = device;
        texture->ttype = MTLTextureType2D;
        texture->pf = MTLPixelFormatRGBA8Unorm;
        texture->w = texture->h = 8;
        texture->d = texture->alen = texture->samples = 1;
        texture->levels = 2;
    }
    [commands beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    expect_metal4_rejection(^{ [encoder copyFromTexture:(id)source toTexture:(id)[NSObject new]]; });
    assert(!encoder.stages);

    const MTLOrigin origin = MTLOriginMake(0, 0, 0);
    [encoder copyFromBuffer:(id)buffer sourceOffset:16 sourceBytesPerRow:256 sourceBytesPerImage:2048
                 sourceSize:MTLSizeMake(8, 8, 1) toTexture:(id)source destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
    [encoder generateMipmapsForTexture:(id)source];
    [encoder copyFromTexture:(id)source toTexture:(id)destination];
    [encoder copyFromTexture:(id)destination sourceSlice:0 sourceLevel:1 sourceOrigin:origin sourceSize:MTLSizeMake(4, 4, 1)
                     toBuffer:(id)buffer destinationOffset:32 destinationBytesPerRow:256 destinationBytesPerImage:1024];
    [encoder endEncoding];
    [commands endCommandBuffer];
    assert(encoder.stages == MTLStageBlit);
    NSArray<RNBlit *> *records = commands->recording->commands->records;
    assert(records.count == 5);
    assert(records[0]->kind == 0 && records[0]->sb == buffer && records[0]->soff == 16 && records[0]->sbpr == 256);
    assert(records[1]->kind == 5 && records[1]->dt == source);
    assert(records[2]->kind == 2 && records[2]->sourceLevel == 0 && records[2]->destLevel == 0);
    assert(records[3]->kind == 2 && records[3]->sourceLevel == 1 && records[3]->sz.width == 4);
    assert(records[4]->kind == 1 && records[4]->st == destination && records[4]->doff == 32 && records[4]->dbpi == 1024);
    puts("Metal 4 texture transfers and mip records: PASS");
}

static void test_metal4_indirect_draws(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RedNaviMTLBuffer *args = [RedNaviMTLBuffer new], *indices = [RedNaviMTLBuffer new];
    args->dev = indices->dev = device;
    args->len = indices->len = 64;
    rn_mtl4_publish_address(args, 0x2000);
    rn_mtl4_publish_address(indices, 0x3000);
    [commands beginCommandBufferWithAllocator:allocator];
    RNRenderPass *pass = [RNRenderPass new];
    id<MTLRenderCommandEncoder> backing = (id)[[RedNaviMTLRenderCommandEncoder alloc]
        initWithCommandBuffer:commands->recording->commands pass:pass];
    id<MTL4RenderCommandEncoder> encoder = [[RNMetal4RenderEncoder alloc] initWithCommandBuffer:commands
        backing:backing depthFormat:MTLPixelFormatInvalid stencilFormat:MTLPixelFormatInvalid];
    commands->encoderOpen = YES;
    RedNaviMTLRenderPipelineState *pipeline = [RedNaviMTLRenderPipelineState new];
    pipeline->dev = device;
    [encoder setRenderPipelineState:(id)pipeline];

    expect_metal4_rejection(^{ [encoder drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:0x2038]; });
    expect_metal4_rejection(^{ [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16
        indexBuffer:0x3001 indexBufferLength:20 indirectBuffer:0x2010]; });
    assert(!pass->drawCount);
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:0x2004];
    [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16
                       indexBuffer:0x3008 indexBufferLength:12 indirectBuffer:0x2010];
    assert(pass->drawCount == 2);
    const RNDraw *draws = pass->draws;
    assert(draws[0].indirect == args && draws[0].indirectOffset == 4 && !draws[0].indexBuf && draws[0].requiresIndirectFirstInstance);
    assert(draws[1].indirect == args && draws[1].indirectOffset == 16 && draws[1].indexBuf == indices &&
           draws[1].indexOffset == 8 && draws[1].indexLength == 12 && draws[1].requiresIndirectFirstInstance);
    [encoder endEncoding];
    [commands endCommandBuffer];
    puts("Metal 4 indirect draw offsets and bounded index records: PASS");
}

// The host test can construct this descriptor on macOS 15.
@interface RNHostMetal4PassDescriptor : NSObject
@property (nonatomic, readonly) MTLRenderPassDescriptor *pass;
@property (nonatomic) MTLVisibilityResultType visibilityResultType;
@property (nonatomic) BOOL supportColorAttachmentMapping;
@end

@implementation RNHostMetal4PassDescriptor
- (instancetype)init {
    if ((self = [super init])) _pass = [MTLRenderPassDescriptor renderPassDescriptor];
    return self;
}
- (id)forwardingTargetForSelector:(SEL)selector { return [_pass respondsToSelector:selector] ? _pass : nil; }
@end

@interface RNHostColorAttachmentMap : NSObject
@property (nonatomic) NSUInteger firstDestination;
- (NSUInteger)getPhysicalIndexForLogicalIndex:(NSUInteger)index;
@end
@implementation RNHostColorAttachmentMap
- (NSUInteger)getPhysicalIndexForLogicalIndex:(NSUInteger)index { return index ? index : self.firstDestination; }
@end

static void test_metal4_color_attachment_mapping(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RNHostMetal4PassDescriptor *descriptor = [RNHostMetal4PassDescriptor new];
    descriptor.pass.renderTargetWidth = descriptor.pass.renderTargetHeight = 16;
    RNHostColorAttachmentMap *map = [RNHostColorAttachmentMap new];
    map.firstDestination = 2;
    [commands beginCommandBufferWithAllocator:allocator];
    id<MTL4RenderCommandEncoder> omitted = [commands renderCommandEncoderWithDescriptor:(id)descriptor];
    assert(omitted);
    expect_metal4_rejection(^{ [omitted setColorAttachmentMap:(id)map]; });
    [omitted endEncoding];

    descriptor.supportColorAttachmentMapping = YES;
    id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:(id)descriptor];
    assert(encoder);
    RedNaviMTLRenderPipelineState *base = [RedNaviMTLRenderPipelineState new];
    base->dev = device;
    RNMetal4RenderPipeline *inherited = [[RNMetal4RenderPipeline alloc]
        initWithTemplate:[MTLRenderPipelineDescriptor new] state:(id)base reflection:nil inheritsColorMapping:YES];
    [encoder setRenderPipelineState:inherited];
    [encoder setColorAttachmentMap:(id)map];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

    map.firstDestination = 8;
    expect_metal4_rejection(^{ [encoder setColorAttachmentMap:(id)map]; });
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    map.firstDestination = 1;
    [encoder setColorAttachmentMap:(id)map];
    [encoder setRenderPipelineState:(id)base];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder setRenderPipelineState:inherited];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder setColorAttachmentMap:nil];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    [commands endCommandBuffer];

    NSArray *records = commands->recording->commands->records;
    assert(records.count == 2);
    RNRenderPass *pass = records[1];
    assert(pass->supportsColorAttachmentMapping && pass->drawCount == 5);
    const uint32_t identity = RN_DRAW_MAPPED_COLORS | RN_VK_COLOR_MAP_IDENTITY;
    assert(pass->draws[0].colorAttachmentMapping == (identity | 2));
    assert(pass->draws[1].colorAttachmentMapping == (identity | 2));
    assert(!pass->draws[2].colorAttachmentMapping);
    assert(pass->draws[3].colorAttachmentMapping == (identity | 1));
    assert(pass->draws[4].colorAttachmentMapping == identity);

    RNRenderPass *legacyPass = [RNRenderPass new];
    RedNaviMTLCommandBuffer *legacyCommands = [[RedNaviMTLCommandBuffer alloc]
        initWithQueue:nil device:device executionQueue:nil handlers:nil];
    RedNaviMTLRenderCommandEncoder *legacy = [[RedNaviMTLRenderCommandEncoder alloc]
        initWithCommandBuffer:legacyCommands pass:legacyPass];
    [legacy setRenderPipelineState:inherited];
    [legacy setColorAttachmentMap:(id)map];
    [legacy drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
    assert(legacyPass->drawCount == 1 && legacyPass->draws[0].colorAttachmentMapping == (identity | 1));
    puts("Metal 4 color attachment mapping and draw snapshots: PASS");
}

static void test_metal4_vertex_strides_and_visibility(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RedNaviMTLBuffer *vertices = [RedNaviMTLBuffer new], *results = [RedNaviMTLBuffer new];
    vertices->dev = results->dev = device;
    vertices->len = 128;
    results->len = 32;
    rn_mtl4_publish_address(vertices, 0x3000);
    RNMetal4ArgumentTable *table = [[RNMetal4ArgumentTable alloc] initWithDevice:device bufferCount:3 textureCount:0
        samplerCount:0 maxAttributeStride:64 label:nil];
    RNMetal4ArgumentTable *fixed = [[RNMetal4ArgumentTable alloc] initWithDevice:device bufferCount:3 textureCount:0
        samplerCount:0 maxAttributeStride:0 label:nil];
    expect_metal4_rejection(^{ [fixed setAddress:0x3000 attributeStride:16 atIndex:1]; });
    expect_metal4_rejection(^{ [table setAddress:0x3000 attributeStride:65 atIndex:1]; });
    expect_metal4_rejection(^{ [table setAddress:0x3000 attributeStride:16 atIndex:3]; });

    [commands beginCommandBufferWithAllocator:allocator];
    RNHostMetal4PassDescriptor *descriptor = [RNHostMetal4PassDescriptor new];
    descriptor.pass.renderTargetWidth = descriptor.pass.renderTargetHeight = 16;
    descriptor.pass.visibilityResultBuffer = (id)results;
    descriptor.visibilityResultType = (MTLVisibilityResultType)2;
    assert(![commands renderCommandEncoderWithDescriptor:(id)descriptor]);
    descriptor.visibilityResultType = MTLVisibilityResultTypeReset;
    results->dev = (id)[NSObject new];
    assert(![commands renderCommandEncoderWithDescriptor:(id)descriptor]);
    results->dev = device;
    id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:(id)descriptor];
    assert(encoder);
    expect_metal4_rejection(^{ [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:4]; });
    expect_metal4_rejection(^{ [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:32]; });
    expect_metal4_rejection(^{ [encoder setVisibilityResultMode:(MTLVisibilityResultMode)3 offset:0]; });
    RedNaviMTLRenderPipelineState *pipeline = [RedNaviMTLRenderPipelineState new];
    pipeline->dev = device;
    pipeline->nvlayout = 2;
    pipeline->vlayout[0] = (rn_vk_vlayout){.binding = 1};
    pipeline->vlayout[1] = (rn_vk_vlayout){.binding = 2, .stride = 8};
    pipeline->dynamicVstride = YES;
    pipeline->dynamicVstrideMask = 1u << 1;
    pipeline->minDynamicVstride[1] = 12;
    [encoder setRenderPipelineState:(id)pipeline];
    [encoder setArgumentTable:table atStages:MTLRenderStageVertex | MTLRenderStageFragment];
    [table setAddress:0x3000 attributeStride:48 atIndex:2];
    [table setAddress:0x3004 atIndex:1];
    expect_metal4_rejection(^{ [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; });
    [table setAddress:0x3004 attributeStride:8 atIndex:1];
    expect_metal4_rejection(^{ [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; });
    [table setAddress:0x3004 attributeStride:16 atIndex:1];
    [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:24];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [table setAddress:0x3008 attributeStride:0 atIndex:1];
    [encoder setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [table setAddress:0x300c atIndex:1];
    expect_metal4_rejection(^{ [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; });
    [table setAddress:0x300c attributeStride:32 atIndex:1];
    [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    descriptor.visibilityResultType = MTLVisibilityResultTypeAccumulate;
    id<MTL4RenderCommandEncoder> next = [commands renderCommandEncoderWithDescriptor:(id)descriptor];
    assert(next);
    [next setVisibilityResultMode:MTLVisibilityResultModeCounting offset:24];
    // Bit 12 would be lost if the mask were narrowed directly to BOOL.
    RedNaviMTLRenderPipelineState *high = [RedNaviMTLRenderPipelineState new];
    high->dev = device;
    high->nvlayout = 1;
    high->vlayout[0] = (rn_vk_vlayout){.binding = 12};
    high->dynamicVstride = YES;
    high->dynamicVstrideMask = 1u << 12;
    RNMetal4ArgumentTable *wide = [[RNMetal4ArgumentTable alloc] initWithDevice:device bufferCount:13 textureCount:0
        samplerCount:0 maxAttributeStride:64 label:nil];
    [next setRenderPipelineState:(id)high];
    [next setArgumentTable:wide atStages:MTLRenderStageVertex];
    [wide setAddress:0x3000 atIndex:12];
    expect_metal4_rejection(^{ [next drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; });
    [wide setAddress:0x3000 attributeStride:16 atIndex:12];
    [next drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [next endEncoding];
    [commands endCommandBuffer];

    NSArray *records = commands->recording->commands->records;
    assert(records.count == 2 && [records[0] isKindOfClass:[RNRenderPass class]] && [records[1] isKindOfClass:[RNRenderPass class]]);
    RNRenderPass *pass = records[0];
    RNRenderPass *accumulate = records[1];
    assert(pass->visibilityBuffer == results && pass->visibilityPolicy == RN_VK_VISIBILITY_RESET && pass->drawCount == 3);
    assert(accumulate->visibilityBuffer == results && accumulate->visibilityPolicy == RN_VK_VISIBILITY_ACCUMULATE &&
           accumulate->drawCount == 1 && accumulate->draws[0].visibilityMode == 2 && accumulate->draws[0].visibilityOffset == 24);
    assert(accumulate->draws[0].vstrideMask == (1u << 12) && accumulate->draws[0].vstrides[12] == 16);
    RNDraw *draws = pass->draws;
    assert(draws[0].vstrideMask == (1u << 1) && draws[0].vstrides[1] == 16 && draws[0].offs[0][1] == 4);
    assert(draws[1].vstrideMask == (1u << 1) && draws[1].vstrides[1] == 0 && draws[1].offs[0][1] == 8);
    assert(draws[2].vstrideMask == (1u << 1) && draws[2].vstrides[1] == 32 && draws[2].offs[0][1] == 12);
    assert(draws[0].visibilityMode == 2 && draws[0].visibilityOffset == 24);
    assert(draws[1].visibilityMode == 1 && draws[1].visibilityOffset == 0);
    assert(draws[2].visibilityMode == 0);
    puts("Metal 4 dynamic vertex strides and visibility records: PASS");
}

static void test_metal4_timestamp_heap(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RNMetal4Allocator *allocator = [[RNMetal4Allocator alloc] initWithDevice:device label:nil];
    RNMetal4CommandBuffer *commands = [[RNMetal4CommandBuffer alloc] initWithDevice:device];
    RedNaviMTLCounterSampleBuffer *samples = [RedNaviMTLCounterSampleBuffer new];
    samples->dev = device;
    samples->sampleCount_ = 3;
    MTL4TimestampHeapEntry entries[] = {{11}, {22}, {33}};
    RedNaviMTLBuffer *storage = [RedNaviMTLBuffer new], *destination = [RedNaviMTLBuffer new];
    storage->dev = destination->dev = device;
    storage->len = sizeof(entries);
    storage->userPtr = entries;
    destination->len = 64;
    rn_mtl4_publish_address(destination, 0x5000);
    id<MTL4CounterHeap> heap = [[RNMetal4CounterHeap alloc] initWithSamples:samples storage:storage];
    assert(heap.type == MTL4CounterHeapTypeTimestamp && heap.count == 3);
    NSData *before = [heap resolveCounterRange:NSMakeRange(1, 2)];
    assert(before.length == 16 && !memcmp(before.bytes, &entries[1], before.length));
    [heap invalidateCounterRange:NSMakeRange(1, 1)];
    NSData *after = [heap resolveCounterRange:NSMakeRange(0, 3)];
    assert(after.length == 24 && !memcmp(after.bytes, entries, after.length));
    assert(entries[0].timestamp == 11 && entries[1].timestamp == 0 && entries[2].timestamp == 33);
    assert(((const MTL4TimestampHeapEntry *)before.bytes)[0].timestamp == 22);
    assert(![heap resolveCounterRange:NSMakeRange(2, NSUIntegerMax)]);
    expect_metal4_rejection(^{ [heap invalidateCounterRange:NSMakeRange(2, 2)]; });

    [commands beginCommandBufferWithAllocator:allocator];
    expect_metal4_rejection(^{ [commands writeTimestampIntoHeap:heap atIndex:3]; });
    [commands writeTimestampIntoHeap:heap atIndex:0];
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    expect_metal4_rejection(^{ [commands writeTimestampIntoHeap:heap atIndex:2]; });
    [encoder writeTimestampWithGranularity:MTL4TimestampGranularityPrecise intoHeap:heap atIndex:2];
    id<MTLFence> waitFence = [[RedNaviMTLFence alloc] initWithDevice:device];
    id<MTLFence> updateFence = [[RedNaviMTLFence alloc] initWithDevice:device];
    [encoder updateFence:waitFence afterEncoderStages:MTLStageDispatch];
    [encoder endEncoding];
    expect_metal4_rejection(^{ [commands resolveCounterHeap:heap withRange:NSMakeRange(1, 2)
        intoBuffer:MTL4BufferRangeMake(0x5008, 8) waitFence:nil updateFence:nil]; });
    expect_metal4_rejection(^{ [commands resolveCounterHeap:heap withRange:NSMakeRange(1, 2)
        intoBuffer:MTL4BufferRangeMake(0x5004, 16) waitFence:nil updateFence:nil]; });
    [commands resolveCounterHeap:heap withRange:NSMakeRange(1, 2) intoBuffer:MTL4BufferRangeMake(0x5008, 16)
        waitFence:waitFence updateFence:updateFence];
    RNHostMetal4PassDescriptor *descriptor = [RNHostMetal4PassDescriptor new];
    descriptor.pass.renderTargetWidth = descriptor.pass.renderTargetHeight = 16;
    id<MTL4RenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:(id)descriptor];
    assert(render);
    expect_metal4_rejection(^{ [render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
        afterStage:MTLRenderStageTile intoHeap:heap atIndex:0]; });
    expect_metal4_rejection(^{ [render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise
        afterStage:MTLRenderStageVertex intoHeap:heap atIndex:3]; });
    [render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise afterStage:MTLRenderStageVertex
                                intoHeap:heap atIndex:1];
    RedNaviMTLRenderPipelineState *pipeline = [RedNaviMTLRenderPipelineState new];
    pipeline->dev = device;
    [render setRenderPipelineState:(id)pipeline];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render writeTimestampWithGranularity:MTL4TimestampGranularityRelaxed afterStage:MTLRenderStageVertex
                                intoHeap:heap atIndex:0];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render writeTimestampWithGranularity:MTL4TimestampGranularityPrecise afterStage:MTLRenderStageVertex | MTLRenderStageFragment
                                intoHeap:heap atIndex:1];
    [render endEncoding];
    [commands endCommandBuffer];

    NSArray *records = commands->recording->commands->records;
    assert(records.count == 9);
    for (NSUInteger i = 0; i < 4; i += 2) {
        RNCounterOp *write = records[i], *save = records[i + 1];
        assert(write->csb == samples && write->kind == 0 && write->bottomOfPipe && write->index == i);
        assert(save->csb == samples && save->kind == 1 && save->index == i && save->count == 1 &&
               save->dst == storage && save->dstOffset == i * sizeof(MTL4TimestampHeapEntry));
    }
    RNFenceOp *signal = records[4], *wait = records[5], *done = records[7];
    RNBlit *copy = records[6];
    assert(signal->ticket && !signal->wait && wait->wait && wait->ticket == signal->ticket);
    assert(copy->kind == 3 && copy->sb == storage && copy->soff == 8 && copy->db == destination &&
           copy->doff == 8 && copy->size == 16);
    assert(!done->wait && done->ticket && done->ticket != signal->ticket);
    RNRenderPass *renderPass = records[8];
    assert(renderPass->drawCount == 2 && renderPass->timestamps.count == 3);
    for (uint32_t i = 0; i < 3; i++) {
        RNRenderTimestamp *ts = renderPass->timestamps[i];
        assert(ts->buffer == storage && ts->offset == (i == 1 ? 0 : 8) && ts->afterDraws == i);
        assert(ts->stage == (i == 2 ? RN_VK_TIMESTAMP_FRAGMENT : RN_VK_TIMESTAMP_VERTEX));
    }
    puts("Metal 4 timestamp heap snapshots, invalidation and fenced GPU resolves: PASS");
}
#endif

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

    // ADA-007: command buffer with an external IOSurface write handoff must wait
    // until Completed on commitAndWaitUntilSubmitted regardless of executable name.
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @4, (id)kIOSurfaceHeight: @4,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(0x42475241)
    });
    assert(surf != NULL);
    RedNaviMTLTexture *surfTex = [RedNaviMTLTexture new];
    surfTex->surf = surf;
    RNRenderPass *rp = [RNRenderPass new];
    rp->nt = 1;
    rp->tex[0] = surfTex;
    rp->store[0] = YES;
    RNHostCommand *handoff = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    handoff->allowFrame = YES;
    [handoff->records addObject:rp];
    assert([handoff hasExternalHandoff]);
    handoff->finish = dispatch_semaphore_create(0);
    dispatch_semaphore_t handoffDone = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        [handoff commitAndWaitUntilSubmitted];
        dispatch_semaphore_signal(handoffDone);
    });
    // Must stay blocked while GPU execution has not finished (past Scheduled).
    assert(dispatch_semaphore_wait(handoffDone, dispatch_time(DISPATCH_TIME_NOW, 80 * NSEC_PER_MSEC)) != 0);
    dispatch_semaphore_signal(handoff->finish);
    assert(!dispatch_semaphore_wait(handoffDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(handoff.status == MTLCommandBufferStatusCompleted);

    // ADA-007: QuartzCore CA::CG::AccelQueue::flush_renderer calls [cb commit]
    // followed by [cb waitUntilScheduled] before handing the front IOSurface to
    // WindowServer. External IOSurface handoffs must also block waitUntilScheduled
    // until Completed (unless handed off via fence-aware DCN async scanout).
    RNHostCommand *schedHandoff = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    schedHandoff->allowFrame = YES;
    [schedHandoff->records addObject:rp];
    assert([schedHandoff hasExternalHandoff]);
    schedHandoff->finish = dispatch_semaphore_create(0);
    dispatch_semaphore_t schedHandoffDone = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        [schedHandoff commit];
        [schedHandoff waitUntilScheduled];
        dispatch_semaphore_signal(schedHandoffDone);
    });
    assert(dispatch_semaphore_wait(schedHandoffDone, dispatch_time(DISPATCH_TIME_NOW, 80 * NSEC_PER_MSEC)) != 0);
    dispatch_semaphore_signal(schedHandoff->finish);
    assert(!dispatch_semaphore_wait(schedHandoffDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(schedHandoff.status == MTLCommandBufferStatusCompleted);

    // Fence-aware DCN async scanout handoff still returns at Scheduled on waitUntilScheduled.
    RNHostCommand *dcnAsync = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    dcnAsync->allowFrame = YES;
    [dcnAsync->records addObject:rp];
    atomic_store_explicit(&dcnAsync->asyncScanoutHandedOff, 1u, memory_order_release);
    dcnAsync->finish = dispatch_semaphore_create(0);
    dispatch_semaphore_t dcnDone = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        [dcnAsync commit];
        [dcnAsync waitUntilScheduled];
        dispatch_semaphore_signal(dcnDone);
    });
    assert(!dispatch_semaphore_wait(dcnDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(dcnAsync.status == MTLCommandBufferStatusScheduled);
    dispatch_semaphore_signal(dcnAsync->finish);
    [dcnAsync waitUntilCompleted];
    assert(dcnAsync.status == MTLCommandBufferStatusCompleted);

    // Canonical shared-surface format collapses UNORM/sRGB companions so older kernels match too.
    assert(rn_shared_surface_canonical_format(MTLPixelFormatBGRA8Unorm) == MTLPixelFormatBGRA8Unorm);
    assert(rn_shared_surface_canonical_format(MTLPixelFormatBGRA8Unorm_sRGB) == MTLPixelFormatBGRA8Unorm);
    assert(rn_shared_surface_canonical_format(MTLPixelFormatRGBA8Unorm) == MTLPixelFormatRGBA8Unorm);
    assert(rn_shared_surface_canonical_format(MTLPixelFormatRGBA8Unorm_sRGB) == MTLPixelFormatRGBA8Unorm);
    assert(rn_shared_surface_canonical_format(MTLPixelFormatBGR10A2Unorm) == MTLPixelFormatBGR10A2Unorm);
    CFRelease(surf);
    surfTex->surf = NULL;
}

static void test_pipe_coverage(void) {
    // Independent raster oracle: arbitrary overlaps, ordering, nesting and gaps.
    uint32_t seed = 41;
    for (unsigned trial = 0; trial < 128; trial++) {
        unsigned char map[32][32] = {0};
        RNCovSet set = {0};
        for (unsigned j = 0; j < RN_COV_RECTS; j++) {
            unsigned a[4];
            for (unsigned k = 0; k < 4; k++) { seed = seed * 1664525u + 1013904223u; a[k] = seed >> 27; }
            RNCovRect r = {MIN(a[0],a[1]), MIN(a[2],a[3]), MAX(a[0],a[1])+1, MAX(a[2],a[3])+1};
            assert(rn_cov_add(&set, r));
            for (unsigned y = r.y; y < r.bottom; y++) for (unsigned x = r.x; x < r.right; x++) map[y][x] = 1;
        }
        unsigned n = 0;
        for (unsigned y = 0; y < 32; y++) for (unsigned x = 0; x < 32; x++) n += map[y][x];
        assert(rn_cov_area(&set) == n);
    }
    RNCovSet set = {0};
    for (unsigned i = 0; i < RN_COV_RECTS; i++) assert(rn_cov_add(&set, (RNCovRect){i,0,i+1,1}));
    assert(rn_cov_add(&set, (RNCovRect){0,0,1,1}) && !rn_cov_add(&set, (RNCovRect){22,0,23,1}));
    RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:nil executionQueue:nil handlers:nil];
    RedNaviMTLTexture *t = [RedNaviMTLTexture new];
    t->w = t->h = 100;
    RNRenderPass *p = [RNRenderPass new];
    p->nt = 1; p->tex[0] = t; p->store[0] = YES;
    [cb->records addObject:p];
    RedNaviMTLRenderPipelineState *pipeline = [RedNaviMTLRenderPipelineState new];
    rn_pass_retain(p, pipeline);
    RNDraw *d = rn_pass_append_draw(p);
    assert(d);
    *d = (RNDraw){.pso=pipeline, .hasScissor=YES, .scissor={0,0,100,5}};
    RNCovSample s;
    const unsigned heights[] = {0,5,6,10,11,25,26,50,51,75,76,99,100};
    const RNCovBucket expected[] = {RN_COV_EMPTY,RN_COV_5,RN_COV_10,RN_COV_10,RN_COV_25,RN_COV_25,
        RN_COV_50,RN_COV_50,RN_COV_75,RN_COV_75,RN_COV_OVER75,RN_COV_OVER75,RN_COV_FULL};
    for (unsigned i = 0; i < sizeof(heights)/sizeof(*heights); i++) {
        d->scissor[3] = heights[i];
        assert(rn_cov_measure(cb,t,&s) == expected[i] && s.bound == 100*heights[i]);
    }
    d->scissor[0] = d->scissor[1] = 95;
    d->scissor[2] = d->scissor[3] = UINT32_MAX;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_5 && s.bound == 25);
    d->scissor[1] = UINT32_MAX;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_EMPTY);
    d->hasScissor = NO;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_FULL && s.flag[RN_COV_UNSCISSORED]);
    p->areaW = 10;
    RNRenderPass *q = [RNRenderPass new];
    q->nt = 1; q->tex[0] = t; q->store[0] = q->clear[0] = YES; q->areaH = 10;
    [cb->records addObject:q];
    assert(rn_cov_measure(cb,t,&s) == RN_COV_25 && s.bound == 1900 && s.flag[RN_COV_MULTI_PASS] && s.flag[RN_COV_PART_CLEAR]);
    q->areaH = 0;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_FULL && s.flag[RN_COV_CLEAR]);
    [cb->records removeLastObject];
    p->dontCare[0] = YES;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_UNKNOWN && s.bound == 10000 && s.flag[RN_COV_DONT_CARE]);
    p->dontCare[0] = NO;
    [cb->records addObjectsFromArray:@[[RNBlit new], [RNDispatch new]]];
    assert(rn_cov_measure(cb,t,&s) == RN_COV_UNKNOWN && s.flag[RN_COV_BLIT] && s.flag[RN_COV_COMPUTE]);
    [cb->records removeLastObject]; [cb->records removeLastObject];
    pipeline->n[1] = 1; pipeline->kind[1][0] = RN_VK_STORAGE_IMAGE;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_UNKNOWN && s.flag[RN_COV_STORAGE]);
    pipeline->n[1] = 0;
    p->resolve[0] = t;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_UNKNOWN && s.flag[RN_COV_RESOLVE]);
    p->resolve[0] = nil;
    RedNaviMTLTexture *view = [RedNaviMTLTexture new]; view->parent = t;
    p->tex[0] = view;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_UNKNOWN && s.flag[RN_COV_ALIAS]);
    p->tex[0] = t;
    d->nscissors = 2;
    assert(rn_cov_measure(cb,t,&s) == RN_COV_UNKNOWN && s.flag[RN_COV_UNSUPPORTED]);
    d->nscissors = 0;
    RNCovTotals before = rn_cov_snapshot();
    rn_diag_note_coverage(cb,t,YES);
    for (unsigned i = 0; i < RN_COV_RECORDS; i++) [cb->records addObject:q];
    assert(rn_cov_measure(cb,t,&s) == RN_COV_UNKNOWN && s.flag[RN_COV_LIMIT]);
    rn_diag_note_coverage(cb,t,YES);
    rn_diag_note_coverage(cb,t,NO);
    RNCovTotals after = rn_cov_snapshot();
    assert(after.total == before.total+3 && after.host == before.host+2 && after.hostPartial == before.hostPartial+1);
    assert(after.hostBound == before.hostBound+11000 && after.hostPixels == before.hostPixels+20000);
    assert(after.buckets[RN_COV_10] == before.buckets[RN_COV_10]+1 && after.buckets[RN_COV_UNKNOWN] == before.buckets[RN_COV_UNKNOWN]+2);
    char line[1000], tiny[6];
    memset(&after, 0xff, sizeof(after));
    assert(rn_cov_format(&after,line,sizeof(line)) < sizeof(line)-1 && strstr(line,"limit=18446744073709551615"));
    assert(rn_cov_format(&after,tiny,sizeof(tiny)) == sizeof(tiny)-1 && !tiny[sizeof(tiny)-1]);
    puts("display-pipe coverage: PASS (union, bins, aliases, mixed writers, limits, host counters)");
}

// Handoff diagnostics (docs/architecture/iosurface-handoff.md, step 0): the counters name the caller and the first
// reason, and none of them changes what a command buffer waits for.
static void test_handoff_diagnostics(void) {
    assert(rn_diag_classify("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight",
                            "_ZN12MetalContext5FlushEbjjb") == RN_DIAG_CALLER_COMPOSITE);
    assert(rn_diag_classify("/System/Library/Frameworks/CoreDisplay.framework/Versions/A/CoreDisplay",
                            "_ZN11CoreDisplay14DisplaySurface14AccessCompleteEv") == RN_DIAG_CALLER_ACCESS_COMPLETE);
    assert(rn_diag_classify("/System/Library/Frameworks/CoreDisplay.framework/Versions/A/CoreDisplay",
                            "_ZN11CoreDisplay11DisplayPipe18RunFullDisplayPipeE13UseCountProxyIPNS_14DisplaySurfaceEE") == RN_DIAG_CALLER_DISPLAY_PIPE);
    assert(rn_diag_classify("/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore",
                            "_ZN2CA3OGL12MetalContext5flushEb") == RN_DIAG_CALLER_CA_FLUSH);
    // The same method name in another image, another method of the right image, and nothing at all are "other".
    assert(rn_diag_classify("/usr/lib/libfoo.dylib", "_ZN12MetalContext5FlushEbjjb") == RN_DIAG_CALLER_OTHER);
    assert(rn_diag_classify("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight",
                            "_ZN12MetalContext9EndUpdateEbb") == RN_DIAG_CALLER_OTHER);
    assert(rn_diag_classify("/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore",
                            "_ZN12MetalContext5FlushEbjjb") == RN_DIAG_CALLER_OTHER);
    assert(rn_diag_classify(NULL, "x") == RN_DIAG_CALLER_OTHER && rn_diag_classify("SkyLight", NULL) == RN_DIAG_CALLER_OTHER);
    assert(rn_diag_caller_for(NULL) == RN_DIAG_CALLER_OTHER);
    assert(rn_diag_caller_for((void *)test_handoff_diagnostics) == RN_DIAG_CALLER_OTHER);
    assert(rn_diag_caller_for((void *)test_handoff_diagnostics) == RN_DIAG_CALLER_OTHER);       // from the cache
    for (unsigned i = 0; i < 64; i++) assert(rn_diag_caller_for((void *)(uintptr_t)(0x1000 + i)) == RN_DIAG_CALLER_OTHER);

    // The first reason a frame was refused, and the more specific one a reservation helper leaves.
    assert(!rn_frame_resources(@[]) && rn_tls_deny_reason == RN_DENY_NO_RECORDS);
    assert(!rn_frame_resources(@[[RNEventOp new]]) && rn_tls_deny_reason == RN_DENY_FOREIGN_EVENT);
    RedNaviMTLTexture *client = [RedNaviMTLTexture new], *plain = [RedNaviMTLTexture new];
    static uint8_t backing;
    client->srcRaw = &backing;
    RNRenderPass *overClient = [RNRenderPass new], *overPlain = [RNRenderPass new];
    overClient->nt = overPlain->nt = 1;
    overClient->tex[0] = client;
    overPlain->tex[0] = plain;
    overClient->store[0] = overPlain->store[0] = YES;
    assert(!rn_frame_resources(@[overClient]) && rn_tls_deny_reason == RN_DENY_CLIENT_MEMORY_TEXTURE);
    assert(rn_frame_resources(@[overPlain]) && rn_tls_deny_reason == RN_DENY_NONE);
    // A hint left by a refusal does not leak into the next one.
    assert(!rn_frame_resources(@[overClient]) && !rn_frame_resources(@[]) && rn_tls_deny_reason == RN_DENY_NO_RECORDS);

    // rn_prepare_frame counts for the caller the command buffer carries.
    RNDiagCaller *composite = rn_diag_caller(RN_DIAG_CALLER_COMPOSITE), *other = rn_diag_caller(RN_DIAG_CALLER_OTHER);
    assert(rn_diag_caller(RN_DIAG_CALLERS + 7) == other);
    const uint64_t deniedBefore = atomic_load(&composite->frameDenied[RN_DENY_CLIENT_MEMORY_TEXTURE]);
    const uint64_t grantedBefore = atomic_load(&composite->frameGranted);
    dispatch_queue_t worker = dispatch_queue_create("test.handoff-diag", DISPATCH_QUEUE_SERIAL);
    RNHostCommand *denied = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    denied->diagCaller = RN_DIAG_CALLER_COMPOSITE;
    [denied->records addObject:overClient];
    assert(!rn_prepare_frame(denied));
    RNHostCommand *granted = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    granted->diagCaller = RN_DIAG_CALLER_COMPOSITE;
    [granted->records addObject:overPlain];
    assert(rn_prepare_frame(granted));
    assert(atomic_load(&composite->frameDenied[RN_DENY_CLIENT_MEMORY_TEXTURE]) == deniedBefore + 1);
    assert(atomic_load(&composite->frameGranted) == grantedBefore + 1);

    // commitAndWaitUntilSubmitted counts the call, the time and whether it waited for completion; it is called
    // from this test, which is no known caller.
    const uint64_t callsBefore = atomic_load(&other->calls), completionBefore = atomic_load(&other->completionWaits);
    const uint64_t waitBefore = atomic_load(&other->waitNs);
    RNHostCommand *command = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    command->finish = dispatch_semaphore_create(0);
    [command commitAndWaitUntilSubmitted];
    assert(command->diagCaller == RN_DIAG_CALLER_OTHER && command.status == MTLCommandBufferStatusScheduled);
    assert(atomic_load(&other->calls) == callsBefore + 1 && atomic_load(&other->completionWaits) == completionBefore);
    dispatch_semaphore_signal(command->finish);
    [command waitUntilCompleted];
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @4, (id)kIOSurfaceHeight: @4,
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @(0x42475241)
    });
    assert(surf != NULL);
    RedNaviMTLTexture *surfTex = [RedNaviMTLTexture new];
    surfTex->surf = surf;
    RNRenderPass *toSurface = [RNRenderPass new];
    toSurface->nt = 1;
    toSurface->tex[0] = surfTex;
    toSurface->store[0] = YES;
    RNHostCommand *handoff = [[RNHostCommand alloc] initWithQueue:nil device:nil executionQueue:worker handlers:worker];
    handoff->allowFrame = YES;
    [handoff->records addObject:toSurface];
    handoff->finish = dispatch_semaphore_create(0);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        dispatch_semaphore_signal(handoff->finish);
    });
    [handoff commitAndWaitUntilSubmitted];
    assert(handoff.status == MTLCommandBufferStatusCompleted);
    assert(atomic_load(&other->calls) == callsBefore + 2 && atomic_load(&other->completionWaits) == completionBefore + 1);
    assert(atomic_load(&other->waitNs) - waitBefore >= 20 * NSEC_PER_MSEC);
    assert(atomic_load(&other->maxWaitNs) >= 20 * NSEC_PER_MSEC);
    CFRelease(surf);
    surfTex->surf = NULL;
    client->srcRaw = NULL;

    // Wrappers of one surface: the second is made while the first is alive, the third after both are gone.
    const uint32_t sid = 0x7fff0001u;
    const uint64_t created = atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_CREATED]);
    const uint64_t sibling = atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_SIBLING]);
    const uint64_t cached = atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_CACHED]);
    const uint64_t current = atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_CURRENT]);
    rn_diag_surface_wrapper(sid, 640, 480, NO, NO);
    rn_diag_surface_wrapper(sid, 640, 480, YES, YES);
    rn_diag_surface_wrapper_gone(sid);
    rn_diag_surface_wrapper_gone(sid);
    rn_diag_surface_wrapper_gone(sid);      // one too many must not go negative or throw
    rn_diag_surface_wrapper(sid, 640, 480, YES, NO);
    rn_diag_surface_wrapper_gone(sid);
    assert(atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_CREATED]) == created + 3);
    assert(atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_SIBLING]) == sibling + 1);
    assert(atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_CACHED]) == cached + 2);
    assert(atomic_load(&rn_diag_wrappers[0][RN_DIAG_WRAP_CURRENT]) == current + 1);
    // A wrapper of the display's size goes to the other bucket.
    const uint64_t displayCreated = atomic_load(&rn_diag_wrappers[1][RN_DIAG_WRAP_CREATED]);
    const uint64_t dimsBefore = atomic_load(&g_scanoutDims);
    atomic_store(&g_scanoutDims, ((uint64_t)1920 << 32) | 1080u);
    rn_diag_surface_wrapper(sid, 1920, 1080, NO, NO);
    rn_diag_surface_wrapper_gone(sid);
    atomic_store(&g_scanoutDims, dimsBefore);
    assert(atomic_load(&rn_diag_wrappers[1][RN_DIAG_WRAP_CREATED]) == displayCreated + 1);

    // The report line names only what happened, ends inside its buffer, and a short buffer is not overrun.
    RNDiagCaller *pipe = rn_diag_caller(RN_DIAG_CALLER_DISPLAY_PIPE);
    rn_diag_add(&pipe->calls, 3);
    rn_diag_add(&pipe->waitNs, 4500000);
    rn_diag_add(&pipe->handoff[RN_HANDOFF_ALIASES_IMPORT], 2);
    rn_diag_add(&pipe->handoff[RN_HANDOFF_TAKEN], 1);
    rn_diag_add(&pipe->exports[RN_EXPORT_SEED_ONLY], 3);
    char line[1000];
    const size_t used = rn_diag_format_caller(RN_DIAG_CALLER_DISPLAY_PIPE, line, sizeof(line));
    assert(used == strlen(line) && used < sizeof(line));
    assert(strstr(line, "caller=display_pipe calls=3 wait_ms=4.5 ") && strstr(line, "handoff{taken=1,aliases_import=2}"));
    assert(strstr(line, "exports{seed_only=3}") && !strstr(line, "denied{") && !strstr(line, "=0,") && !strstr(line, "=0}"));
    char tiny[24];
    memset(tiny, 0x7f, sizeof(tiny));
    const size_t clipped = rn_diag_format_caller(RN_DIAG_CALLER_DISPLAY_PIPE, tiny, 16);
    assert(clipped == 15 && strlen(tiny) == 15 && tiny[16] == 0x7f && !strncmp(tiny, line, 15));
    assert(rn_diag_format_caller(RN_DIAG_CALLERS, line, sizeof(line)) == 0 && !line[0]);
    assert(rn_diag_format_wrappers(line, sizeof(line)) == strlen(line) && strstr(line, "wrappers other{created=") && strstr(line, " display_size{created="));
    // A caller that only had frames refused is reported; one with nothing counted is not.
    assert(!rn_diag_caller_active(RN_DIAG_CALLER_CA_FLUSH) && !rn_diag_caller_active(RN_DIAG_CALLERS));
    rn_diag_add(&rn_diag_caller(RN_DIAG_CALLER_CA_FLUSH)->frameDenied[RN_DENY_SURFACE_SYNC], 1);
    assert(rn_diag_caller_active(RN_DIAG_CALLER_CA_FLUSH));
    rn_diag_format_caller(RN_DIAG_CALLER_CA_FLUSH, line, sizeof(line));
    assert(strstr(line, "caller=ca_flush calls=0 ") && strstr(line, " denied{surface_sync=1}"));
    // The export of a leased surface to host memory is skipped only with the switch on, and only for the surface
    // that holds a lease which skips the writeback.
    RedNaviMTLTexture *leasedTex = [RedNaviMTLTexture new], *otherTex = [RedNaviMTLTexture new];
    const RNScanoutCopy leases[2] = {{leasedTex, {.token = 1}, YES}, {otherTex, {.token = 2}, NO}};
    assert(!rn_scanout_lease_skips_export(leases, 2, leasedTex, NO));
    assert(rn_scanout_lease_skips_export(leases, 2, leasedTex, YES));
    assert(!rn_scanout_lease_skips_export(leases, 2, otherTex, YES));          // a lease that keeps its writeback
    assert(!rn_scanout_lease_skips_export(leases, 1, otherTex, YES));          // beyond the count
    assert(!rn_scanout_lease_skips_export(leases, 0, leasedTex, YES));         // no lease taken yet
    assert(!rn_scanout_lease_skips_export(leases, 2, [RedNaviMTLTexture new], YES));
    // A block created before the leases are taken sees them through __block storage; a plain local is copied as it was.
    {
        __block struct { RNScanoutCopy copies[2]; } shared = {0};
        __block unsigned sharedCount = 0;
        struct { RNScanoutCopy copies[2]; } copied = {0};
        unsigned copiedCount = 0;
        BOOL (^seesShared)(void) = ^{ return rn_scanout_lease_skips_export(shared.copies, sharedCount, leasedTex, YES); };
        BOOL (^seesCopied)(void) = ^{ return rn_scanout_lease_skips_export(copied.copies, copiedCount, leasedTex, YES); };
        shared.copies[0] = copied.copies[0] = leases[0];
        sharedCount = copiedCount = 1;
        assert(seesShared() && !seesCopied());
    }
    // The switch follows the environment when it is set; without it the file decides, and no file means off.
    {
        const char *value = getenv("RN_MTL_SCANOUT_HANDOFF");
        struct stat marker;
        const BOOL expected = !rn_pipe_handoff_enabled() && (value && *value ? strcmp(value, "1") == 0 :
            stat("/Users/Shared/rednavi-scanout-handoff", &marker) == 0);
        assert(rn_scanout_handoff_enabled() == expected && rn_scanout_handoff_enabled() == expected);
        // A lease must still preserve host pixels if export is unavailable
        // and the seed-only handoff was not requested.
        RNEnvFlags env = {.skipScanoutReadback = YES};
        assert(rn_scanout_skip_writeback(&env) == expected);
        env.skipScanoutReadback = NO;
        assert(!rn_scanout_skip_writeback(&env));
    }
    // A deferred read keeps the original writer, even if the same slot is reused before retirement.
    {
        const uint64_t writes = atomic_load(&rn_diag_leased_writes), reads = atomic_load(&rn_diag_leased_host_reads);
        const uint32_t sid = 0x7ffe0001u;
        const unsigned pipe = RN_DIAG_CALLER_DISPLAY_PIPE, composite = RN_DIAG_CALLER_COMPOSITE;
        rn_diag_leased_write(0, 0, 5, pipe, 11);
        assert(!rn_diag_leased_host_read(0, 0, 5, composite, 11).serial);
        rn_diag_leased_write(sid, 0, 5, pipe, 11);
        assert(!rn_diag_leased_host_read(sid, 1, 5, composite, 11).serial);
        assert(!rn_diag_leased_host_read(sid, 0, 4, composite, 11).serial);
        assert(!rn_diag_leased_host_read(sid + 1, 0, 5, composite, 11).serial);
        RNDiagRead hit = rn_diag_leased_host_read(sid, 0, 5, composite, 12);
        assert(hit.serial && hit.writer == pipe && hit.reader == composite && hit.image == RN_IMAGE_DIFFERENT);
        rn_diag_leased_write(sid, 1, 5, composite, 12);
        RNDiagRead same = rn_diag_leased_host_read(sid, 1, 5, pipe, 12);
        assert(same.serial != hit.serial && same.image == RN_IMAGE_SAME && same.plane == 1);
        rn_diag_leased_write(sid, 0, 6, composite, 13);
        assert(!rn_diag_leased_host_read(sid, 0, 5, composite, 11).serial);
        for (uint32_t i = 0; i < 3 * RN_DIAG_LEASED_SLOTS; i++) rn_diag_leased_write(0x7ffd0000u + i, 0, i, pipe, 11);
        assert(atomic_load(&rn_diag_leased_used) == RN_DIAG_LEASED_SLOTS);
        assert(!rn_diag_leased_host_read(sid, 0, 6, pipe, 11).serial);
        const uint32_t last = 3 * RN_DIAG_LEASED_SLOTS - 1;
        RNDiagRead unknown = rn_diag_leased_host_read(0x7ffd0000u + last, 0, last, pipe, 0);
        assert(unknown.serial && unknown.image == RN_IMAGE_UNKNOWN);
        assert(atomic_load(&rn_diag_leased_writes) == writes + 3 + 3 * RN_DIAG_LEASED_SLOTS);
        assert(atomic_load(&rn_diag_leased_host_reads) == reads + 3);
        rn_diag_import_done(hit, RN_IMPORT_DMA);
        rn_diag_import_done(same, RN_IMPORT_COMPARED);
        rn_diag_import_done(unknown, RN_IMPORT_FAILED);
        assert(rn_diag_event_count == 3 && rn_diag_results[RN_IMPORT_DMA] == 1);
        assert(rn_diag_format_import(line, sizeof(line), rn_diag_events[0]) == strlen(line));
        assert(strstr(line, "plane=0 writer=display_pipe reader=composite image=different fallback=0 result=dma"));
        assert(rn_diag_format_import(line, 4, rn_diag_events[1]) == 3 && line[3] == 0);
        rn_diag_report_imports(NO);
        assert(!rn_diag_event_count);
        for (unsigned i = 0; i <= RN_DIAG_IMPORT_EVENTS; i++) {
            RNDiagRead r = rn_diag_leased_host_read(0x7ffd0000u + last, 0, last, pipe, 11);
            rn_diag_import_done(r, RN_IMPORT_UNCONFIRMED);
        }
        assert(rn_diag_event_count == RN_DIAG_IMPORT_EVENTS && rn_diag_event_drops == 1);
        assert(rn_diag_results[RN_IMPORT_UNCONFIRMED] == RN_DIAG_IMPORT_EVENTS + 1);
        rn_diag_format_wrappers(line, sizeof(line));
        assert(strstr(line, " leased{writes=") && strstr(line, ",host_reads=") && strstr(line, rn_scanout_handoff_enabled() ? ",skip_export=1}" : ",skip_export=0}"));
    }
    // Every reason has a name: a new one added without its string would print "(null)".
    for (unsigned i = 0; i < RN_DENY_COUNT; i++) assert(rn_diag_deny_names[i] && rn_diag_deny_names[i][0]);
    for (unsigned i = 0; i < RN_HANDOFF_COUNT; i++) assert(rn_diag_handoff_names[i] && rn_diag_handoff_names[i][0]);
    for (unsigned i = 0; i < RN_EXPORT_COUNT; i++) assert(rn_diag_export_names[i] && rn_diag_export_names[i][0]);
    // No report without the switch in a process the kernel gave no display role; with the role, every ten seconds.
    BOOL echo = YES;
    if (!getenv("RN_MTL_HANDOFF_DIAG")) assert(rn_diag_report_interval(&echo) == 0 && !echo);
    if (!getenv("RN_MTL_HANDOFF_DIAG")) {
        const unsigned capsBefore = atomic_load(&g_direct_scanout_caps);
        atomic_store(&g_direct_scanout_caps, RN_CAP_DISPLAY_ROLE | RN_CAP_DISPLAY_ROLE_ENFORCED);
        assert(rn_diag_report_interval(&echo) == 10 && !echo);
        atomic_store(&g_direct_scanout_caps, capsBefore);
    }
    rn_diag_report(YES);
    puts("Metal handoff diagnostics: callers, frame refusal reasons, wait accounting, wrappers and report lines: PASS");
}

static void test_reservation(void) {
    RNFrameResources *first = [RNFrameResources new];
    [first->reads addObject:@100];
    [first->writes addObject:@200];
    [first->reads addObject:@400];
    rn_frame_publish_staging_uploads(first, [NSMutableSet setWithObject:@400]);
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
    unsigned imports, exports;
    BOOL rejectBuffer;
}
@end
@implementation RNMockSurfaceTexture
- (BOOL)syncFromSurfaceWithResult:(RNDiagImportResult *)result { imports++; return YES; }
- (BOOL)syncFromBuffer { return !rejectBuffer; }
- (BOOL)syncToSurface { exports++; return YES; }
@end

static unsigned scanout_finish_calls;
static BOOL scanout_finish_ready;

static kern_return_t test_finish_scanout(io_connect_t connection, struct rn_uc_dcn_lease lease, uint32_t seed, BOOL ready) {
    assert(connection == 4 && ready == scanout_finish_ready && seed == lease.token + 10);
    scanout_finish_calls++;
    return lease.token == 1 ? kIOReturnBadArgument : kIOReturnSuccess;
}

static void test_scanout_finish_result(void) {
    RNMockSurfaceTexture *first = [RNMockSurfaceTexture new], *second = [RNMockSurfaceTexture new];
    first->surfSeed = 11;
    second->surfSeed = 12;
    RNScanoutCopy copies[] = {
        {first, {.token = 1}, YES},
        {second, {.token = 2}, YES},
    };
    scanout_finish_ready = YES;
    scanout_finish_calls = 0;
    assert(!rn_finish_scanout_copies(4, copies, 2, YES, test_finish_scanout));
    assert(scanout_finish_calls == 2 && first->exports == 1 && second->exports == 0);

    scanout_finish_ready = NO;
    scanout_finish_calls = 0;
    assert(!rn_finish_scanout_copies(4, copies, 2, NO, test_finish_scanout));
    assert(scanout_finish_calls == 2 && first->exports == 1 && second->exports == 0);

    // ADA-054: when staged scanout is skipped (backoff streak active) for a
    // surface whose writeback was skipped, CPU mirror recovery must still run.
    RNMockSurfaceTexture *skipped = [RNMockSurfaceTexture new];
    skipped->scanoutSkipRemaining = 1;
    assert(rn_stage_scanout(NULL, 0, skipped, YES));
    assert(skipped->exports == 1 && skipped->scanoutSkipRemaining == 0);
    skipped->scanoutSkipRemaining = 1;
    assert(rn_stage_scanout(NULL, 0, skipped, NO));
    assert(skipped->exports == 1 && skipped->scanoutSkipRemaining == 0);
}

static void test_surface_dma_storage(void) {
    RNMockSurfaceTexture *t = [RNMockSurfaceTexture new];
    const unsigned lengths[] = {0, 1, RN_DMA_INLINE, RN_DMA_INLINE + 1, 100};
    for (unsigned k = 0; k < sizeof(lengths) / sizeof(lengths[0]); k++) {
        RNDmaImport dma = {0};
        const unsigned n = lengths[k];
        for (unsigned i = 0; i < n; i++) {
            RNDmaEntry entry = {.texture = t, .seed = i + 1, .sharedGen = 2 * i,
                .digest = {i + 5, i + 7}, .digestValid = (BOOL)(i % 2)};
            rn_vk_host_copy copy = {.pitch = 1024, .offset = i * 64};
            if (i == RN_DMA_INLINE) {
                // Reject an impossible spill without losing earlier entries.
                assert(!rn_append_dma_import(&dma, SIZE_MAX, entry, copy, 64));
                assert(dma.entries == dma.stackEntries && dma.count == i);
            }
            assert(rn_append_dma_import(&dma, 1000, entry, copy, 64));
            assert((dma.entries == dma.stackEntries) == (i < RN_DMA_INLINE));
        }
        RNDmaEntry *original = dma.entries;
        RNDmaImport *moved = rn_move_dma_import(&dma);
        assert(!dma.entries && !dma.copies && !dma.bytes && !dma.count);
        if (!n) { assert(!moved); continue; }
        assert(moved && moved->count == n && moved->bytes == n * 64);
        assert(moved->entries == (n > RN_DMA_INLINE ? original : moved->stackEntries));
        assert((uintptr_t)moved->copies % _Alignof(rn_vk_host_copy) == 0);
        for (unsigned i = 0; i < n; i++) {
            RNDmaEntry e = moved->entries[i];
            assert(e.texture == t && e.seed == i + 1 && e.sharedGen == 2 * i);
            assert(e.digest.lo == i + 5 && e.digest.hi == i + 7 && e.digestValid == (BOOL)(i % 2));
            assert(moved->copies[i].pitch == 1024 && moved->copies[i].offset == i * 64);
        }
        rn_free_dma_import(moved);
        free(moved);
    }
}

static void test_surface_dma_fallback(void) {
    RNMockSurfaceTexture *cpu = [RNMockSurfaceTexture new];
    RNMockSurfaceTexture *gpu = [RNMockSurfaceTexture new];
    NSDictionary *properties = @{
        (__bridge NSString *)kIOSurfaceWidth: @4,
        (__bridge NSString *)kIOSurfaceHeight: @4,
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
    };
    cpu->surf = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
    assert(cpu->surf);

    RNDmaImport dma = {0};
    assert(rn_append_dma_import(&dma, 1, (RNDmaEntry){.texture = cpu}, (rn_vk_host_copy){0}, 0));
    assert(IOSurfaceLock(cpu->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    assert(rn_fallback_dma_import(&dma));
    assert(!dma.count && !dma.entries && cpu->imports == 1);

    // The shared entry was published without a CPU writeback. A failed copy
    // must abort the whole import even though the other surface is CPU-backed.
    assert(rn_append_dma_import(&dma, 2, (RNDmaEntry){.texture = cpu}, (rn_vk_host_copy){0}, 0));
    assert(rn_append_dma_import(&dma, 2, (RNDmaEntry){.texture = gpu, .sharedGen = 42}, (rn_vk_host_copy){0}, 0));
    assert(IOSurfaceLock(cpu->surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    assert(!rn_fallback_dma_import(&dma));
    assert(!dma.count && !dma.entries && !dma.copies);
    assert(cpu->imports == 1 && gpu->imports == 0);

    // Re-locking can see a different generation. A failed batch cannot credit a successful DMA either.
    const uint32_t sid = IOSurfaceGetID(cpu->surf);
    rn_diag_leased_write(sid, 0, 17, RN_DIAG_CALLER_ACCESS_COMPLETE, 7);
    cpu->surfSeedValid = YES;
    cpu->surfSeed = 18;
    const uint64_t changed = rn_diag_results[RN_IMPORT_CHANGED_SEED], failed = rn_diag_results[RN_IMPORT_FAILED];
    for (unsigned i = 0; i < 2; i++) {
        RNDiagRead read = rn_diag_leased_host_read(sid, 0, 17, RN_DIAG_CALLER_COMPOSITE, 8);
        assert(read.serial);
        assert(rn_append_dma_import(&dma, 1, (RNDmaEntry){.texture = cpu, .seed = 17, .diagRead = read}, (rn_vk_host_copy){0}, 0));
        assert(!IOSurfaceLock(cpu->surf, kIOSurfaceLockReadOnly, NULL));
        if (!i) assert(rn_fallback_dma_import(&dma));
        else assert(rn_finish_dma_import(&dma, NO));
    }
    assert(rn_diag_results[RN_IMPORT_CHANGED_SEED] == changed + 1 && rn_diag_results[RN_IMPORT_FAILED] == failed + 1);

    // Hardened v2 publish guards: concurrent CPU mutation advancing the seed
    // between GPU completion and RN_SHARED_SURF_PUBLISH must be rejected without
    // bumping the seed a second time; mirror publish must never advance the seed.
    RNMockSurfaceTexture *pub = [RNMockSurfaceTexture new];
    NSDictionary *pubProps = @{
        (__bridge NSString *)kIOSurfaceWidth: @64,
        (__bridge NSString *)kIOSurfaceHeight: @64,
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString *)kIOSurfacePixelFormat: @0x42475241u,
    };
    pub->surf = IOSurfaceCreate((__bridge CFDictionaryRef)pubProps);
    assert(pub->surf);
    pub->w = 64;
    pub->h = 64;
    pub->d = 1;
    pub->levels = 1;
    pub->samples = 1;
    pub->alen = 1;
    pub->texel = 4;
    pub->pf = MTLPixelFormatBGRA8Unorm;
    pub->surfId = IOSurfaceGetID(pub->surf);
    pub->surfAllocSize = IOSurfaceGetAllocSize(pub->surf);
    pub->img = (rn_vk_image *)(uintptr_t)0x1; // non-null sentinel for rn_texture_supports_shared_surface
    const uint32_t initialSeed = IOSurfaceGetSeed(pub->surf);
    // Simulate a concurrent CPU mutation advancing seed past `initialSeed`:
    assert(IOSurfaceLock(pub->surf, 0, NULL) == kIOReturnSuccess);
    uint32_t mutatedSeed = 0;
    assert(IOSurfaceUnlock(pub->surf, 0, &mutatedSeed) == kIOReturnSuccess && mutatedSeed != initialSeed);
    // Passing stale `initialSeed` to PUBLISH with alreadyLocked=NO must fail before touching the bridge.
    assert(!rn_call_shared_surface(YES, RN_SHARED_SURF_PUBLISH, pub, initialSeed, NO, NULL, NULL, NULL, NULL));
    assert(IOSurfaceGetSeed(pub->surf) == mutatedSeed);
    // Mirror publish with available=NO must be a non-fatal no-op and must not bump the seed again.
    pub->img = NULL; // clear sentinel before rn_vk_image_set_shared_vram_gen
    pub->surfSeed = mutatedSeed;
    pub->surfSeedValid = YES;
    rn_publish_shared_surface_at_seed(pub, NO);
    assert(IOSurfaceGetSeed(pub->surf) == mutatedSeed);
    assert(pub->exports == 0);

    // Small UI surfaces (<= RN_DMA_HASH_ALWAYS_BYTES) keep host CPU writeback intact
    // unless eager mode is explicitly forced; large surfaces skip writeback once a
    // distinct verified consumer is active.
    assert(!rn_shared_surface_allows_skip_writeback(pub, 0u, NO));
    assert(!rn_shared_surface_allows_skip_writeback(pub, RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE, NO));
    assert(rn_shared_surface_allows_skip_writeback(pub, 0u, YES));
    RNMockSurfaceTexture *bigPub = [RNMockSurfaceTexture new];
    bigPub->w = 1920;
    bigPub->h = 1080;
    bigPub->texel = 4;
    assert(!rn_shared_surface_allows_skip_writeback(bigPub, 0u, NO));
    assert(rn_shared_surface_allows_skip_writeback(bigPub, RN_SHARED_SURF_FLAG_CONSUMER_ACTIVE, NO));
}

static void test_event_boundaries(void) {
    RNMockSurfaceTexture *producer = [RNMockSurfaceTexture new], *consumer = [RNMockSurfaceTexture new];
    static uint8_t data;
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
    consumer->rejectBuffer = YES;
    assert(!rn_import_segment(work, 2, written));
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
    const size_t imported = rn_copy_surface_pixels(mirror, row, pixels, pitch, row, rows, YES, "test", NO, &damage);
    assert(imported >= 2 && imported < 2 * row);
    assert(damage.first == 4 && damage.end == rows && mirror[4 * row] == 1 && mirror[rows * row - 1] == 2);
    assert(!rn_copy_surface_pixels(mirror, row, pixels, pitch, row, rows, YES, "test", NO, &damage));
    assert(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    assert(IOSurfaceGetSeed(surface) == seed);

    assert(IOSurfaceLock(surface, 0, NULL) == kIOReturnSuccess);
    mirror[4 * row] = 3;
    const size_t exported = rn_copy_surface_pixels(pixels, pitch, mirror, row, row, rows, YES, "test", YES, &damage);
    assert(exported && exported < row);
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

static void test_staging_upload_publication(void) {
    // Keep the probe textures out of reads/writes: the idle and reservation
    // checks must reach stagingUploads, not short-circuit on another hazard.
    RNFrameResources *pending = [[RNFrameResources alloc] initFast];
    RNFrameResources *reader = [RNFrameResources new];
    RedNaviMTLTexture *first = [RedNaviMTLTexture new], *fallback = [RedNaviMTLTexture new];
    RedNaviMTLTexture *unrelated = [RedNaviMTLTexture new];
    [reader->reads addObject:first];
    assert(rn_frame_enter(pending) == pending);
    rn_frame_publish_staging_uploads(pending, [NSMutableSet setWithObject:first]);
    assert(!rn_frame_available(reader));

    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_semaphore_t started = dispatch_semaphore_create(0), published = dispatch_semaphore_create(0);
    // Reproduce a reader inside containsObject: while fallback wants to grow the set.
    [frameCondition lock];
    dispatch_async(queue, ^{
        NSMutableSet *batch = [NSMutableSet setWithObject:fallback];
        dispatch_semaphore_signal(started);
        rn_frame_publish_staging_uploads(pending, batch);
        dispatch_semaphore_signal(published);
    });
    assert(!dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(dispatch_semaphore_wait(published, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC)) != 0);
    assert(![pending->stagingUploads containsObject:fallback]);
    [frameCondition unlock];
    assert(!dispatch_semaphore_wait(published, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(!rn_frame_available(reader)); // Fallback must not drop the first upload.
    [reader->reads setSet:[NSSet setWithObject:fallback]];
    assert(!rn_frame_available(reader));

    // Concurrent misses exercise the hash table while additions force it to grow.
    dispatch_group_t probes = dispatch_group_create();
    for (unsigned i = 0; i < 4; i++) dispatch_group_async(probes, queue, ^{
        dispatch_semaphore_signal(started);
        for (unsigned j = 0; j < 2048; j++) rn_wait_for_texture_idle(unrelated);
    });
    for (unsigned i = 0; i < 4; i++)
        assert(!dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    for (unsigned i = 0; i < 256; i++) @autoreleasepool {
        NSMutableSet *batch = [NSMutableSet new];
        for (unsigned j = 0; j < 8; j++) [batch addObject:[RedNaviMTLTexture new]];
        rn_frame_publish_staging_uploads(pending, batch);
    }
    assert(!dispatch_group_wait(probes, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    [frameCondition lock];
    assert(pending->stagingUploads.count == 2 + 256 * 8);
    [frameCondition unlock];

    dispatch_async(queue, ^{
        dispatch_semaphore_signal(started);
        rn_wait_for_texture_idle(fallback);
        dispatch_semaphore_signal(published);
    });
    assert(!dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(dispatch_semaphore_wait(published, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC)) != 0);
    rn_frame_leave(pending);
    assert(!dispatch_semaphore_wait(published, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(rn_frame_available(reader));
    puts("Metal concurrent staging upload publication and texture idle waits: PASS");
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
    RNDraw *dw = pass->drawCount ? &pass->draws[pass->drawCount - 1] : NULL;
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
    // a stage-in region that cannot be read clears the earlier one (here a buffer too short, then a wrong class, then an offset that would wrap)
    [ce setStageInRegion:MTLRegionMake3D(1, 2, 3, 4, 5, 6)];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    assert(((RNDispatch *)cb->records.lastObject)->hasStageInRegion);
    [ce setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)buf30 indirectBufferOffset:NSUIntegerMax - 3];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    assert(!((RNDispatch *)cb->records.lastObject)->hasStageInRegion);
    [ce setStageInRegion:MTLRegionMake3D(1, 2, 3, 4, 5, 6)];
    [ce setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)samp indirectBufferOffset:0];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    assert(!((RNDispatch *)cb->records.lastObject)->hasStageInRegion);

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

    NSArray<RedNaviMTLBinding *> *mtlBindings = rn_build_reflection_bindings(0, NO, &rinfo, reflSpv, sizeof(reflSpv), NULL);
    assert(mtlBindings.count == 4);
    assert([mtlBindings[0] isKindOfClass:[MTLArgument class]] && [mtlBindings[0] conformsToProtocol:@protocol(MTLBinding)]);
    assert([mtlBindings[0].name isEqualToString:@"my_ubo"] && mtlBindings[0].index == 0);
    assert([mtlBindings[2].name isEqualToString:@"vs_tex_2"] && mtlBindings[2].textureType == MTLTextureType2D);
    assert([mtlBindings[3].name isEqualToString:@"vs_smp_1"] && mtlBindings[3].index == 1);

    NSArray<RedNaviMTLBinding *> *glBindings = rn_build_reflection_bindings(0, YES, &rinfo, reflSpv, sizeof(reflSpv), NULL);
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

    // 5. Encoder supports up to RN_MTL_MAX_TEXTURES (128) texture slots.
    RedNaviMTLRenderCommandEncoder *re = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:recordedPass];
    RedNaviMTLRenderPipelineState *pso = [RedNaviMTLRenderPipelineState new];
    [re setRenderPipelineState:(id<MTLRenderPipelineState>)pso];
    [re setFragmentTexture:(id<MTLTexture>)t2 atIndex:63];
    [re setFragmentTexture:(id<MTLTexture>)t2 atIndex:RN_MTL_MAX_TEXTURES - 1];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    RNDraw *lastDraw = recordedPass->drawCount ? &recordedPass->draws[recordedPass->drawCount - 1] : NULL;
    assert(lastDraw && lastDraw->texs[1][63] == t2 && lastDraw->texs[1][RN_MTL_MAX_TEXTURES - 1] == t2);

    // 5b. RedNaviMTLDepthStencilState SPI getters used by AppleMetalOpenGLRenderer.
    RedNaviMTLDepthStencilState *dsLess = [RedNaviMTLDepthStencilState new];
    dsLess->ds.depth_test = 1; dsLess->ds.depth_write = 1; dsLess->ds.depth_cmp = (unsigned)MTLCompareFunctionLess;
    assert([dsLess readsDepth] && [dsLess writesDepth] && ![dsLess readsStencil] && ![dsLess writesStencil]);
    RedNaviMTLDepthStencilState *dsAlwaysWrite = [RedNaviMTLDepthStencilState new];
    dsAlwaysWrite->ds.depth_test = 1; dsAlwaysWrite->ds.depth_write = 1; dsAlwaysWrite->ds.depth_cmp = (unsigned)MTLCompareFunctionAlways;
    assert(![dsAlwaysWrite readsDepth] && [dsAlwaysWrite writesDepth]);
    RedNaviMTLDepthStencilState *dsStencil = [RedNaviMTLDepthStencilState new];
    dsStencil->ds.stencil_test = 1; dsStencil->ds.front.write_mask = 0xffu;
    assert([dsStencil readsStencil] && [dsStencil writesStencil]);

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
    // Default (no boot-arg): global Metal (same as gate=2), still respecting rednavi-off,
    // per-process denylist (!Name / rednavi-deny), and boot/auth daemon exclusions.
    assert(rn_gate_eval(NO, NO, -1, YES, RN_SHARED_ON_DENIED));
    assert(rn_gate_eval(NO, NO, -1, YES, RN_SHARED_ON_MISSING));
    assert(rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_DENIED));
    assert(rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_MISSING));
    assert(rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_UNLISTED));
    assert(rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_LISTED));
    assert(rn_gate_eval(NO, NO, -1, NO, RN_SHARED_ON_EMPTY));
    assert(!rn_gate_eval_safe(NO, NO, -1, NO, YES, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));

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

    tf = fopen(tmpPath, "w");
    assert(tf);
    fputs("CustomOnlyApp\r\n", tf);
    for (unsigned i = 0; i < 128; i++) fputc('x', tf);
    fputs("\n", tf);
    fclose(tf);
    assert(rn_read_shared_on_state(tmpPath, "CustomOnlyApp") == RN_SHARED_ON_INVALID);
    assert(!rn_gate_allowlist_lookup("CustomOnlyApp", tmpPath));
    assert(!rn_gate_allowlist_lookup("WindowServer", tmpPath));
    assert(!rn_gate_eval(NO, NO, 1, NO, RN_SHARED_ON_INVALID));

    tf = fopen(tmpPath, "w");
    assert(tf);
    const char invalid[] = "CustomOnlyApp\0garbage\n";
    assert(fwrite(invalid, 1, sizeof(invalid) - 1, tf) == sizeof(invalid) - 1);
    fclose(tf);
    assert(rn_read_shared_on_state(tmpPath, "CustomOnlyApp") == RN_SHARED_ON_INVALID);
    unlink(tmpPath);
    assert(symlink("/dev/null", tmpPath) == 0);
    assert(rn_read_shared_on_state(tmpPath, "CustomOnlyApp") == RN_SHARED_ON_INVALID);
    unlink(tmpPath);

    assert(rn_gate_allowlist_lookup("WindowServer", "/nonexistent/rednavi/allowlist.txt"));
    assert(rn_gate_allowlist_lookup("Antigravity", "/nonexistent/rednavi/allowlist.txt"));
    assert(!rn_gate_allowlist_lookup("ArbitraryDaemon", "/nonexistent/rednavi/allowlist.txt"));

    // 3b. Tier-1 macOS core desktop UI allowlist parity (packaged file + compiled fallback)
    //     and safety exclusions for auth/lock/CoreImage-heavy agents.
    const char *const tier1Ui[] = {
        "Finder", "Dock", "com.apple.dock.extra", "DockHelper",
        "ControlCenter", "NotificationCenter", "Spotlight",
        "System Settings", "Terminal", "WindowManager",
        "iconservicesagent", "WallpaperAgent", "WallpaperAerialsExtension",
        "WallpaperVideoExtension", "WallpaperDynamicExtension",
        "WallpaperImageExtension", "WallpaperGradientExtension",
        "NeptuneOneWallpaper",
    };
    for (size_t i = 0; i < sizeof(tier1Ui) / sizeof(tier1Ui[0]); i++) {
        assert(rn_gate_allowlist_lookup(tier1Ui[i], "/nonexistent/rednavi/allowlist.txt"));
        assert(rn_gate_allowlist_lookup(tier1Ui[i], "RedNaviMTL/allowlist.txt"));
    }
    const char *const excludedAgents[] = {
        "loginwindow", "SecurityAgent", "efilogin-helper",
        "Installer Progress", "screencaptureui",
    };
    for (size_t i = 0; i < sizeof(excludedAgents) / sizeof(excludedAgents[0]); i++) {
        assert(!rn_gate_allowlist_lookup(excludedAgents[i], "/nonexistent/rednavi/allowlist.txt"));
        assert(!rn_gate_allowlist_lookup(excludedAgents[i], "RedNaviMTL/allowlist.txt"));
    }

    // 3c. Bounded per-process denylist (!ProcessName in rednavi-on and dedicated rednavi-deny).
    //     Negation beats positive listing, overrides allowlist/gate=2/RN_METAL_COMPUTE,
    //     bare "!" is rejected as invalid, and hostile/unreadable deny files do not kill allowlist.
    tf = fopen(tmpPath, "w");
    assert(tf);
    fputs("# inline negation test\nFinder\n!Finder\n!Spotlight\nTerminal\n", tf);
    fclose(tf);
    assert(rn_read_shared_on_state(tmpPath, "Finder") == RN_SHARED_ON_EXCLUDED);
    assert(rn_read_shared_on_state(tmpPath, "Spotlight") == RN_SHARED_ON_EXCLUDED);
    assert(rn_read_shared_on_state(tmpPath, "Terminal") == RN_SHARED_ON_LISTED);
    assert(rn_read_shared_on_state(tmpPath, "Dock") == RN_SHARED_ON_UNLISTED);
    assert(!rn_gate_allowlist_lookup("Finder", tmpPath));
    assert(rn_gate_allowlist_lookup("Terminal", tmpPath));
    unlink(tmpPath);

    // Negation-only rednavi-on excludes named processes under both gate=1 and global default (-1),
    // and does not grant unlisted processes access under allowlist mode (gate=1).
    tf = fopen(tmpPath, "w");
    assert(tf);
    fputs("!BadApp\n", tf);
    fclose(tf);
    assert(rn_read_shared_on_state(tmpPath, "BadApp") == RN_SHARED_ON_EXCLUDED);
    assert(rn_read_shared_on_state(tmpPath, "OtherApp") == RN_SHARED_ON_UNLISTED);
    assert(!rn_gate_eval(NO, NO, -1, NO, rn_read_shared_on_state(tmpPath, "BadApp")));
    assert(!rn_gate_eval(NO, NO, 1, NO, rn_read_shared_on_state(tmpPath, "OtherApp")));
    assert(rn_gate_eval(NO, NO, -1, YES, rn_read_shared_on_state(tmpPath, "WindowServer")));
    unlink(tmpPath);

    // Bare "!" line is malformed and must fail as RN_SHARED_ON_INVALID.
    tf = fopen(tmpPath, "w");
    assert(tf);
    fputs("Finder\n!\n", tf);
    fclose(tf);
    assert(rn_read_shared_on_state(tmpPath, "Finder") == RN_SHARED_ON_INVALID);
    unlink(tmpPath);

    // Denylist precedence matrix via rn_gate_eval_ex / rn_process_denied.
    assert(rn_process_denied(RN_SHARED_ON_EXCLUDED, RN_SHARED_ON_MISSING));
    assert(rn_process_denied(RN_SHARED_ON_MISSING, RN_SHARED_ON_LISTED));
    assert(rn_process_denied(RN_SHARED_ON_LISTED, RN_SHARED_ON_EXCLUDED));
    assert(!rn_process_denied(RN_SHARED_ON_LISTED, RN_SHARED_ON_UNLISTED));
    assert(!rn_process_denied(RN_SHARED_ON_MISSING, RN_SHARED_ON_DENIED));
    assert(!rn_process_denied(RN_SHARED_ON_MISSING, RN_SHARED_ON_INVALID));
    // Denied process is refused even under gate=2, allowlist, or RN_METAL_COMPUTE=1.
    assert(!rn_gate_eval_ex(NO, NO, 2, YES, RN_SHARED_ON_EXCLUDED, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_ex(NO, YES, 2, YES, RN_SHARED_ON_LISTED, RN_SHARED_ON_LISTED));
    assert(!rn_gate_eval_ex(NO, YES, 1, YES, RN_SHARED_ON_MISSING, RN_SHARED_ON_EXCLUDED));
    assert(!rn_gate_eval_ex(NO, NO, -1, YES, RN_SHARED_ON_EMPTY, RN_SHARED_ON_LISTED));
    // Unlisted, sandbox-denied (EACCES), or invalid/symlink deny file does not block allowlisted apps.
    assert(rn_gate_eval_ex(NO, NO, 2, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_UNLISTED));
    assert(rn_gate_eval_ex(NO, NO, 1, YES, RN_SHARED_ON_DENIED, RN_SHARED_ON_DENIED));
    assert(rn_gate_eval_ex(NO, NO, 1, YES, RN_SHARED_ON_MISSING, RN_SHARED_ON_INVALID));
    // Boot/auth daemon safety under global admission (rednavi_mtl_gate=2).
    assert(rn_is_boot_critical_daemon("loginwindow"));
    assert(rn_is_boot_critical_daemon("SecurityAgent"));
    assert(rn_is_boot_critical_daemon("efilogin-helper"));
    assert(rn_is_boot_critical_daemon("Installer Progress"));
    assert(!rn_is_boot_critical_daemon("WindowServer"));
    assert(!rn_is_boot_critical_daemon("SomeGame"));
    // Excluded by default even under gate=2, unless explicitly opted in via rednavi-on or RN_METAL_COMPUTE=1.
    assert(!rn_gate_eval_safe(NO, NO, 2, NO, YES, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_safe(NO, NO, 2, YES, YES, RN_SHARED_ON_EMPTY, RN_SHARED_ON_MISSING));
    assert(rn_gate_eval_safe(NO, YES, 2, NO, YES, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    assert(rn_gate_eval_safe(NO, NO, 2, NO, YES, RN_SHARED_ON_LISTED, RN_SHARED_ON_MISSING));
    // Non-boot apps & games are admitted cleanly under gate=2.
    assert(rn_gate_eval_safe(NO, NO, 2, NO, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    // An ordinary, unlisted client can request the production device without opening the desktop gate.
    assert(rn_gate_eval_request(NO, NO, "1", 1, NO, NO, RN_SHARED_ON_UNLISTED, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_request(NO, NO, "0", 1, NO, NO, RN_SHARED_ON_UNLISTED, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_request(NO, NO, "1", 0, NO, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_request(YES, NO, "1", 1, NO, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_request(NO, NO, "1", 1, NO, YES, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_request(NO, NO, "1", 1, NO, NO, RN_SHARED_ON_EXCLUDED, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_request(NO, NO, "1", 1, NO, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_LISTED));
    assert(!rn_gate_eval_request(NO, NO, "1", 1, NO, NO, RN_SHARED_ON_DENIED, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_request(NO, NO, "1", 1, NO, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_INVALID));

    // 4. Worker-alias normalization (ADA-002 / PI-008).
    char norm[64];
    rn_normalize_process_name("SimMetalHost (iPhone 16)", norm, sizeof(norm));
    assert(strcmp(norm, "SimMetalHost") == 0);
    rn_normalize_process_name("SimMetalHost (Vision Pro)", norm, sizeof(norm));
    assert(strcmp(norm, "SimMetalHost") == 0);
    rn_normalize_process_name("SimMetalHost", norm, sizeof(norm));
    assert(strcmp(norm, "SimMetalHost") == 0);
    rn_normalize_process_name("OtherWorker (1)", norm, sizeof(norm));
    assert(strcmp(norm, "OtherWorker (1)") == 0);
    rn_normalize_process_name(NULL, norm, sizeof(norm));
    assert(norm[0] == '\0');
}

// rn_gate() asks about the arguments of the process the plug-in is loaded into.
static int chromium_gpu_own_argv_child(void) {
    return rn_gate_default_chromium_gpu("metal_command_lifecycle_test") ? 0 : 1;
}

static void test_chromium_gpu_admission(char *executable, char *const envp[]) {
    const char *const gpu[] = {"Devin Helper", "--type=gpu-process", "--shared-files", NULL};
    const char *const renderer[] = {"Devin Helper (Renderer)", "--type=renderer", "--shared-files", NULL};
    const char *const lookalikes[] = {"--type=gpu-process", "--type=gpu-process-foo", "--type=gpu", "-type=gpu-process", NULL};

    // 1. Only the exact argument counts, and argv[0] is not an argument.
    assert(rn_argv_is_chromium_gpu_process(3, gpu));
    assert(!rn_argv_is_chromium_gpu_process(3, renderer));
    assert(!rn_argv_is_chromium_gpu_process(4, lookalikes));
    assert(!rn_argv_is_chromium_gpu_process(1, gpu));
    assert(!rn_argv_is_chromium_gpu_process(3, NULL));

    // 2. A GPU process that no list names is a hit of the bundle allowlist, with the packaged file and with the built-in table;
    //    the other process types of the same application are not.
    const char *const none = "/nonexistent/rednavi/allowlist.txt";
    assert(!rn_gate_allowlist_lookup("Devin Helper", none));
    assert(!rn_gate_allowlist_lookup("Devin Helper", "RedNaviMTL/allowlist.txt"));
    assert(rn_gate_chromium_gpu_lookup("Devin Helper", none, 3, gpu));
    assert(rn_gate_chromium_gpu_lookup("Devin Helper", "RedNaviMTL/allowlist.txt", 3, gpu));
    assert(!rn_gate_chromium_gpu_lookup("Devin Helper (Renderer)", none, 3, renderer));
    assert(!rn_gate_chromium_gpu_lookup("Devin Helper (Renderer)", "RedNaviMTL/allowlist.txt", 3, renderer));
    assert(!rn_gate_chromium_gpu_lookup("Devin", none, 1, gpu));

    // 3. The bundle allowlist keeps one helper out of the rule with "!Name", and a malformed one lists nobody.
    char tmpPath[128];
    snprintf(tmpPath, sizeof(tmpPath), "/tmp/rednavi_chromium_gpu_test_%d.txt", getpid());
    FILE *tf = fopen(tmpPath, "w");
    assert(tf);
    fputs("WindowServer\n!Devin Helper\n", tf);
    fclose(tf);
    assert(!rn_gate_chromium_gpu_lookup("Devin Helper", tmpPath, 3, gpu));
    assert(rn_gate_chromium_gpu_lookup("MiniMax Code Helper", tmpPath, 3, gpu));
    tf = fopen(tmpPath, "w");
    assert(tf);
    fputs("WindowServer\n!\n", tf);
    fclose(tf);
    assert(rn_read_shared_on_state(tmpPath, "MiniMax Code Helper") == RN_SHARED_ON_INVALID);
    assert(!rn_gate_chromium_gpu_lookup("MiniMax Code Helper", tmpPath, 3, gpu));
    tf = fopen(tmpPath, "w");
    assert(tf);
    fputs("# a list without names\n", tf);
    fclose(tf);
    assert(rn_read_shared_on_state(tmpPath, "MiniMax Code Helper") == RN_SHARED_ON_EMPTY);
    assert(rn_gate_chromium_gpu_lookup("MiniMax Code Helper", tmpPath, 3, gpu));
    unlink(tmpPath);

    // 4. The hit admits under rednavi_mtl_gate=1 and under the global default gate, and every refusal of a listed process refuses it.
    const BOOL hit = rn_gate_chromium_gpu_lookup("Devin Helper", none, 3, gpu);
    const BOOL miss = rn_gate_chromium_gpu_lookup("Devin Helper (Renderer)", none, 3, renderer);
    assert(rn_gate_eval_safe(NO, NO, 1, hit, NO, RN_SHARED_ON_DENIED, RN_SHARED_ON_DENIED));
    assert(rn_gate_eval_safe(NO, NO, -1, hit, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_safe(NO, NO, 1, miss, NO, RN_SHARED_ON_DENIED, RN_SHARED_ON_DENIED));
    assert(rn_gate_eval_safe(NO, NO, -1, miss, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));
    assert(!rn_gate_eval_safe(YES, NO, 1, hit, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));      // /Users/Shared/rednavi-off
    assert(!rn_gate_eval_safe(NO, NO, 0, hit, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));       // rednavi_mtl_gate=0
    assert(!rn_gate_eval_safe(NO, NO, 1, hit, NO, RN_SHARED_ON_MISSING, RN_SHARED_ON_LISTED));        // /Users/Shared/rednavi-deny
    assert(!rn_gate_eval_safe(NO, NO, -1, hit, NO, RN_SHARED_ON_EXCLUDED, RN_SHARED_ON_MISSING));     // "!Name" in /Users/Shared/rednavi-on
    assert(!rn_gate_eval_safe(NO, NO, 1, hit, rn_is_boot_critical_daemon("loginwindow"), RN_SHARED_ON_MISSING, RN_SHARED_ON_MISSING));

    // 5. This process was started without the argument, the child is started with it.
    assert(!rn_gate_default_chromium_gpu("metal_command_lifecycle_test"));
    pid_t child;
    char *const args[] = {executable, "--type=gpu-process", "--chromium-gpu-own-argv", NULL};
    assert(posix_spawnp(&child, executable, NULL, NULL, args, envp) == 0);
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

typedef struct {
    unsigned count;
    char keys[16][64];
    char vals[16][256];
} RNSimEnvCapture;

static void capture_sim_env(const char *key, const char *val, void *ctx) {
    RNSimEnvCapture *cap = (RNSimEnvCapture *)ctx;
    assert(cap->count < 16);
    snprintf(cap->keys[cap->count], sizeof(cap->keys[0]), "%s", key);
    snprintf(cap->vals[cap->count], sizeof(cap->vals[0]), "%s", val);
    cap->count++;
}

static void test_sim_env_admission(void) {
    // ADA-010: simulator env import must reject symlinks, wrong owner, group/world-writable
    // files, oversize/NUL payloads, unknown keys, path-bearing keys, and invalid values.
    char dir[128];
    snprintf(dir, sizeof(dir), "/tmp/rednavi_simenv_%d", getpid());
    assert(mkdir(dir, 0700) == 0);

    char validPath[192], linkPath[192], bigPath[192], nulPath[192];
    snprintf(validPath, sizeof(validPath), "%s/valid.env", dir);
    snprintf(linkPath, sizeof(linkPath), "%s/link.env", dir);
    snprintf(bigPath, sizeof(bigPath), "%s/big.env", dir);
    snprintf(nulPath, sizeof(nulPath), "%s/nul.env", dir);

    const uid_t me = geteuid();
    RNSimEnvCapture cap = {0};

    // Missing file returns 0.
    assert(rn_load_sim_env_file(validPath, me, capture_sim_env, &cap) == 0 && cap.count == 0);

    FILE *f = fopen(validPath, "w");
    assert(f != NULL);
    fputs("# comment line\n"
          "RN_MTL_ASYNC_FRAMES=0\n"
          "RN_DIAG=1   \r\n"
          "RN_DIAG=2\n"
          "RN_DIAG=yes\n"
          "RN_PROFILE_TRACE_FILE=/private/var/tmp/rednavi-sim_1.trace\n"
          "RN_PROFILE_TRACE_FILE=/private/var/tmp/rednavi-../escape\n"
          "RN_PROFILE_TRACE_FILE=/private/var/tmp/rednavi-sub/dir\n"
          "RN_PROFILE_TRACE_FILE=/tmp/rednavi-wrong\n"
          "RN_VK_DIR=/tmp/evil\n"
          "RN_AIR_DIR=/tmp/evil\n"
          "RN_AIR_TRANSLATOR_DIR=/tmp/evil\n"
          "DYLD_INSERT_LIBRARIES=/tmp/evil.dylib\n"
          "RN_UNKNOWN_FLAG=1\n"
          "PATH=/tmp\n", f);
    fclose(f);
    assert(chmod(validPath, 0600) == 0);

    // Valid file accepts only allowlisted typed entries.
    assert(rn_load_sim_env_file(validPath, me, capture_sim_env, &cap) == 3);
    assert(cap.count == 3);
    assert(strcmp(cap.keys[0], "RN_MTL_ASYNC_FRAMES") == 0 && strcmp(cap.vals[0], "0") == 0);
    assert(strcmp(cap.keys[1], "RN_DIAG") == 0 && strcmp(cap.vals[1], "1") == 0);
    assert(strcmp(cap.keys[2], "RN_PROFILE_TRACE_FILE") == 0 &&
           strcmp(cap.vals[2], "/private/var/tmp/rednavi-sim_1.trace") == 0);

    // Wrong expected owner UID is rejected.
    memset(&cap, 0, sizeof(cap));
    assert(rn_load_sim_env_file(validPath, me + 1, capture_sim_env, &cap) == 0 && cap.count == 0);

    // Group-writable or world-writable file is rejected.
    assert(chmod(validPath, 0660) == 0);
    assert(rn_load_sim_env_file(validPath, me, capture_sim_env, &cap) == 0 && cap.count == 0);
    assert(chmod(validPath, 0602) == 0);
    assert(rn_load_sim_env_file(validPath, me, capture_sim_env, &cap) == 0 && cap.count == 0);
    assert(chmod(validPath, 0600) == 0);

    // Symlink is rejected (O_NOFOLLOW).
    assert(symlink(validPath, linkPath) == 0);
    assert(rn_load_sim_env_file(linkPath, me, capture_sim_env, &cap) == 0 && cap.count == 0);

    // Oversize file (>8192 bytes) is rejected.
    f = fopen(bigPath, "w");
    assert(f != NULL);
    for (unsigned i = 0; i < 900; i++) fputs("RN_DIAG=1\n", f);
    fclose(f);
    assert(chmod(bigPath, 0600) == 0);
    assert(rn_load_sim_env_file(bigPath, me, capture_sim_env, &cap) == 0 && cap.count == 0);

    // Embedded NUL byte is rejected.
    f = fopen(nulPath, "wb");
    assert(f != NULL);
    const char withNul[] = "RN_DIAG=1\0RN_VIDEO_DISABLE=1\n";
    assert(fwrite(withNul, 1, sizeof(withNul) - 1, f) == sizeof(withNul) - 1);
    fclose(f);
    assert(chmod(nulPath, 0600) == 0);
    assert(rn_load_sim_env_file(nulPath, me, capture_sim_env, &cap) == 0 && cap.count == 0);

    unlink(validPath);
    unlink(linkPath);
    unlink(bigPath);
    unlink(nulPath);
    rmdir(dir);
}

@interface RNHostSelectorProbe : NSObject
@end
@implementation RNHostSelectorProbe
@end

static void test_aggregate_selector_refusal(void) {
    const SEL selector = @selector(swizzle);
    assert(!class_getInstanceMethod([RNHostSelectorProbe class], selector));
    assert(!rn_resolve_default([RNHostSelectorProbe class], @selector(resolveInstanceMethod:), selector));
    assert(!class_getInstanceMethod([RNHostSelectorProbe class], selector));
    // ADA-026: device resolver must also refuse aggregate returns (MTLSize) and originalObject.
    assert(!rn_resolve_device_selector([RNHostSelectorProbe class], @selector(maxThreadsPerThreadgroup), NO));
    assert(!rn_resolve_device_selector([RNHostSelectorProbe class], sel_registerName("originalObject"), NO));
    assert(!class_getInstanceMethod([RNHostSelectorProbe class], @selector(maxThreadsPerThreadgroup)));
    // Audited scalar selector resolves cleanly.
    const SEL prot = sel_registerName("protectionOptions");
    assert(rn_resolve_device_selector([RNHostSelectorProbe class], prot, NO));
    assert(class_getInstanceMethod([RNHostSelectorProbe class], prot) != NULL);
}

static NSData *rn_test_metallib_with_extern(void) {
    // 2 entries: type 2 (kernel "k0") and type 3 (extern "_ext0").
    const struct { const char *name; uint8_t type; } specs[2] = {
        {"k0", 2},
        {"_ext0", 3},
    };
    NSMutableData *entries = [NSMutableData data];
    for (unsigned i = 0; i < 2; i++) {
        const unsigned nameLen = (unsigned)strlen(specs[i].name) + 1;
        const uint32_t size = 4 + (6 + nameLen) + 7 + 30 + 14 + 4;
        const uint16_t l16 = (uint16_t)nameLen, l1 = 1, l24 = 24, l8 = 8;
        const uint64_t offt[3] = {0, 0, 0}, mdsz = 4;
        NSMutableData *e = [NSMutableData data];
        [e appendBytes:&size length:4];
        [e appendBytes:"NAME" length:4]; [e appendBytes:&l16 length:2]; [e appendBytes:specs[i].name length:nameLen];
        [e appendBytes:"TYPE" length:4]; [e appendBytes:&l1 length:2]; [e appendBytes:&specs[i].type length:1];
        [e appendBytes:"OFFT" length:4]; [e appendBytes:&l24 length:2]; [e appendBytes:offt length:24];
        [e appendBytes:"MDSZ" length:4]; [e appendBytes:&l8 length:2]; [e appendBytes:&mdsz length:8];
        [e appendBytes:"ENDT" length:4];
        assert(e.length == size);
        [entries appendData:e];
    }
    NSMutableData *lib = [NSMutableData dataWithLength:0x58];
    uint8_t *h = lib.mutableBytes;
    memcpy(h, "MTLB", 4);
    const uint64_t flOff = 0x58, flSize = entries.length, bcOff = 0x58 + 4 + entries.length, bcSize = 4;
    memcpy(h + 0x18, &flOff, 8); memcpy(h + 0x20, &flSize, 8); memcpy(h + 0x48, &bcOff, 8); memcpy(h + 0x50, &bcSize, 8);
    const uint32_t cnt = 2;
    [lib appendBytes:&cnt length:4];
    [lib appendData:entries];
    [lib appendBytes:"BC\xC0\xDE" length:4];
    return lib;
}

static void test_desktop_ui_spi_fixes(void) {
    // 1. RedNaviMTLTexture must refuse -length (matching MTLIOAccelTexture) so QuartzCore's
    //    respondsToSelector:@selector(length) probe does not misclassify textures as buffers.
    assert(!rn_resolve_default([RedNaviMTLTexture class], @selector(resolveInstanceMethod:), @selector(length)));
    RedNaviMTLTexture *rootTex = [RedNaviMTLTexture new];
    assert(![rootTex respondsToSelector:@selector(length)]);

    // 2. RedNaviMTLTexture isDrawable and didModifyData (root and child view, mock-safe).
    rootTex->isDrawable_ = YES;
    rootTex->surfSeedValid = YES;
    rootTex->seedClean = 12;
    assert([rootTex isDrawable] == YES);
    RedNaviMTLTexture *childView = [RedNaviMTLTexture new];
    childView->parent = rootTex;
    childView->isDrawable_ = rootTex->isDrawable_;
    assert([childView isDrawable] == YES);
    [childView didModifyData];
    assert(rootTex->surfSeedValid == NO && rootTex->seedClean == 0);
    assert(rootTex.globalTraceObjectID != 0 && childView.globalTraceObjectID != 0);
    assert(rootTex.globalTraceObjectID != childView.globalTraceObjectID);

    // 3. RedNaviMTLFunction bitCodeHash returns the real 32-byte SHA-256 digest pointer.
    RedNaviMTLFunction *fn = [RedNaviMTLFunction new];
    fn->bitcode = [NSData dataWithBytes:"BC\xC0\xDEtest" length:8];
    uint8_t expectedSha[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(fn->bitcode.bytes, (CC_LONG)fn->bitcode.length, expectedSha);
    const void *hashPtr = [fn bitCodeHash];
    assert(hashPtr != NULL && memcmp(hashPtr, expectedSha, CC_SHA256_DIGEST_LENGTH) == 0);

    // 4. RedNaviMTLLibrary externFunctionNames returns @[] on ordinary libs and TYPE=3 names on extern libs.
    RedNaviMTLLibrary *emptyLib = [RedNaviMTLLibrary new];
    assert([emptyLib.externFunctionNames isKindOfClass:[NSArray class]] && emptyLib.externFunctionNames.count == 0);
    NSError *err = nil;
    RedNaviMTLLibrary *extLib = [[RedNaviMTLLibrary alloc] initWithDevice:nil data:rn_test_metallib_with_extern() error:&err];
    assert(extLib && !err);
    assert(extLib.functionNames.count == 2);
    assert(extLib.externFunctionNames.count == 1 && [extLib.externFunctionNames[0] isEqualToString:@"_ext0"]);

    // 5. RedNaviMTLCommandQueue priority SPI methods return NO directly; getters answer normal priority;
    //    globalTraceObjectID is unique/non-zero.
    RedNaviMTLCommandQueue *q = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
    assert(![q setGPUPriority:1]);
    assert(![q setGPUPriority:1 offset:0]);
    assert(![q setBackgroundGPUPriority:1]);
    assert(![q setBackgroundGPUPriority:1 offset:0]);
    assert(![q _setGPUPriority:1 backgroundPriority:1]);
    assert([q getGPUPriority] == 2);
    assert([q getBackgroundGPUPriority] == 2);
    assert(q.globalTraceObjectID != 0);
    RedNaviMTLCommandBuffer *cb = (RedNaviMTLCommandBuffer *)[q commandBuffer];
    assert(cb && cb.globalTraceObjectID != 0 && cb.globalTraceObjectID != q.globalTraceObjectID);
    RedNaviMTLComputeCommandEncoder *ce = [[RedNaviMTLComputeCommandEncoder alloc] initWithCommandBuffer:cb];
    RedNaviMTLBlitCommandEncoder *be = [[RedNaviMTLBlitCommandEncoder alloc] initWithCommandBuffer:cb];
    RedNaviMTLRenderCommandEncoder *re = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:[RNRenderPass new]];
    assert(ce.globalTraceObjectID != 0 && be.globalTraceObjectID != 0 && re.globalTraceObjectID != 0);

    // 6. Protocol type lookup covers MTLLibrarySPI / MTLFunctionSPI / MTLTextureSPI.
    assert(rn_selector_types(@selector(externFunctionNames)) != NULL);
    assert(rn_selector_types(@selector(bitCodeHash)) != NULL);
    assert(rn_selector_types(@selector(didModifyData)) != NULL);
    assert(rn_selector_types(@selector(isDrawable)) != NULL);

    // 7. Stitched-library SPI overrides are installed on the device class so private CoreImage
    //    stitching entry points cannot fall through to _MTLDevice and dereference NULL.
    static Class stitchDevCls = Nil;
    if (!stitchDevCls) {
        stitchDevCls = objc_allocateClassPair([NSObject class], "RNHostStitchDeviceProbe", 0);
        assert(stitchDevCls != Nil);
        rn_compute_install(stitchDevCls, [NSObject class]);
        objc_registerClassPair(stitchDevCls);
    }
    const char *const stitchSels[] = {
        "newLibraryWithStitchedDescriptor:error:",
        "newLibraryWithStitchedDescriptor:completionHandler:",
        "newLibraryWithStitchedDescriptorSPI:error:",
        "newLibraryWithStitchedDescriptor:destinationBinaryArchive:error:",
        "newLibraryWithDescriptor:destinationBinaryArchive:error:",
        "newLibraryWithDAG:functions:error:",
        "newLibraryWithCIFilters:imageFilterFunctionInfo:error:",
        "newLibraryWithImageFilterFunctionsSPI:imageFilterFunctionInfo:error:",
        "newBinaryArchiveWithDescriptor:error:",
        "newBinaryArchiveWithDescriptor:options:error:",
        "newBinaryLibraryWithOptions:url:error:",
        "lookupRecompiledBinaryArchive:",
        "recordBinaryArchiveUsage:",
        "supportsBinaryArchives",
        "supportsBinaryLibraries",
    };
    for (size_t i = 0; i < sizeof(stitchSels) / sizeof(stitchSels[0]); i++) {
        assert(class_getInstanceMethod(stitchDevCls, sel_registerName(stitchSels[i])) != NULL);
    }
    // 8. Binary archive refusal returns MTLBinaryArchiveErrorInvalidFile without aborting inside MTLLoader.
    rn_caps_provenance baProv = RN_CAPS_PROBE;
    assert(rn_caps_answer("supportsBinaryArchives", &baProv) == 0 && baProv == RN_CAPS_REFUSAL);
    assert(rn_caps_answer("supportsBinaryLibraries", &baProv) == 0 && baProv == RN_CAPS_REFUSAL);
    NSError *baErr = rn_binary_archive_unsupported_error();
    assert(baErr != nil && [baErr.domain isEqualToString:MTLBinaryArchiveDomain] &&
           baErr.code == MTLBinaryArchiveErrorInvalidFile);
    id probeDev = [stitchDevCls new];
    NSError *callErr = nil;
    id ba = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
        probeDev, sel_registerName("newBinaryArchiveWithDescriptor:error:"), [MTLBinaryArchiveDescriptor new], &callErr);
    assert(ba == nil);
    id bao = ((id (*)(id, SEL, id, NSUInteger, NSError **))objc_msgSend)(
        probeDev, sel_registerName("newBinaryArchiveWithDescriptor:options:error:"), [MTLBinaryArchiveDescriptor new], 0, &callErr);
    assert(bao == nil);
    assert(!((BOOL (*)(id, SEL))objc_msgSend)(probeDev, sel_registerName("supportsBinaryArchives")));
    assert(!((BOOL (*)(id, SEL))objc_msgSend)(probeDev, sel_registerName("supportsBinaryLibraries")));
    // Even after rn_compute_install attaches rn_add_default_resolver to RedNaviMTLTexture,
    // respondsToSelector:@selector(length) must still answer NO.
    assert(![rootTex respondsToSelector:@selector(length)]);

    // 9. CoreAnimation's 2-arg compute descriptor SPI (e.g. compute_average_luma on macOS 26)
    //    and mesh descriptor convenience selectors must be installed directly on the device class
    //    so _MTLDevice does not bypass RedNaviMTL via [self compiler].
    const char *const descSels[] = {
        "newComputePipelineStateWithDescriptor:error:",
        "newComputePipelineStateWithDescriptor:completionHandler:",
        "newRenderPipelineStateWithMeshDescriptor:error:",
        "newRenderPipelineStateWithMeshDescriptor:completionHandler:",
    };
    for (size_t i = 0; i < sizeof(descSels) / sizeof(descSels[0]); i++) {
        assert(class_getInstanceMethod(stitchDevCls, sel_registerName(descSels[i])) != NULL);
    }
    RedNaviMTLFunction *lumaFn = [RedNaviMTLFunction new];
    lumaFn->name = @"compute_average_luma";
    lumaFn->type = MTLFunctionTypeKernel;
    lumaFn->dev = (id<MTLDevice>)probeDev;
    MTLComputePipelineDescriptor *lumaDesc = [MTLComputePipelineDescriptor new];
    lumaDesc.label = @"CA compute_average_luma";
    lumaDesc.computeFunction = (id<MTLFunction>)lumaFn;
    NSError *lumaErr = nil;
    id directLumaPso = rn_archive_compute_pipeline((id<MTLDevice>)probeDev, lumaDesc, 0, NULL, &lumaErr);
    assert(directLumaPso != nil && [directLumaPso isKindOfClass:[RedNaviMTLComputePipelineState class]]);
    assert([((id<MTLComputePipelineState>)directLumaPso).label isEqualToString:@"CA compute_average_luma"]);
    if (rn_gate()) {
        lumaErr = nil;
        id lumaPso = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(
            probeDev, sel_registerName("newComputePipelineStateWithDescriptor:error:"), lumaDesc, &lumaErr);
        assert(lumaPso != nil && [lumaPso isKindOfClass:[RedNaviMTLComputePipelineState class]]);
        assert([((id<MTLComputePipelineState>)lumaPso).label isEqualToString:@"CA compute_average_luma"]);
        dispatch_semaphore_t lumaDone = dispatch_semaphore_create(0);
        __block id asyncLumaPso = nil;
        void (^lumaHandler)(id, NSError *) = ^(id pso, NSError *e) {
            (void)e;
            asyncLumaPso = pso;
            dispatch_semaphore_signal(lumaDone);
        };
        ((void (*)(id, SEL, id, id))objc_msgSend)(
            probeDev, sel_registerName("newComputePipelineStateWithDescriptor:completionHandler:"), lumaDesc, lumaHandler);
        assert(dispatch_semaphore_wait(lumaDone, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
        assert(asyncLumaPso != nil && [asyncLumaPso isKindOfClass:[RedNaviMTLComputePipelineState class]]);
    }

    // 10. Linear buffer/client-memory textures only carry mip level 0; refusing mipmapLevelCount > 1
    //     matches Metal rules and lets CoreAnimation fall back to newTextureWithDescriptor: +
    //     replaceRegion: + generateMipmapsForTexture: instead of sampling zeroed mip levels.
    MTLTextureDescriptor *linearOk = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:108 height:72 mipmapped:NO];
    MTLTextureDescriptor *linearMip = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:108 height:72 mipmapped:YES];
    assert(linearMip.mipmapLevelCount == 7);
    assert(!rn_client_texture_descriptor_supported(nil));
    assert(rn_client_texture_descriptor_supported(linearOk));
    assert(!rn_client_texture_descriptor_supported(linearMip));
    MTLTextureDescriptor *linearArr = [linearOk copy];
    linearArr.textureType = MTLTextureType2DArray;
    linearArr.arrayLength = 2;
    assert(!rn_client_texture_descriptor_supported(linearArr));
    MTLTextureDescriptor *linear3D = [linearOk copy];
    linear3D.textureType = MTLTextureType3D;
    linear3D.depth = 2;
    assert(!rn_client_texture_descriptor_supported(linear3D));
    MTLTextureDescriptor *linearMSAA = [linearOk copy];
    linearMSAA.textureType = MTLTextureType2DMultisample;
    linearMSAA.sampleCount = 4;
    assert(!rn_client_texture_descriptor_supported(linearMSAA));

    uint8_t clientBytes[64] = {0};
    __block int deallocCalls = 0;
    void (^trackDealloc)(void *, NSUInteger) = ^(void *p, NSUInteger l) { (void)p; (void)l; deallocCalls++; };
    assert(rn_texture_over_bytes((id<MTLDevice>)probeDev, linearMip, clientBytes, 32768, 0, 432, trackDealloc) == nil);
    assert(rn_texture_over_bytes((id<MTLDevice>)probeDev, linearArr, clientBytes, 65536, 0, 432, trackDealloc) == nil);
    assert(rn_texture_over_bytes((id<MTLDevice>)probeDev, linearOk, NULL, 32768, 0, 432, trackDealloc) == nil);
    assert(deallocCalls == 0);

    RedNaviMTLBuffer *linearBuf = [RedNaviMTLBuffer new];
    linearBuf->dev = (id<MTLDevice>)probeDev;
    linearBuf->len = 65536;
    assert([linearBuf newTextureWithDescriptor:linearMip offset:0 bytesPerRow:432] == nil);
    assert([linearBuf newTiledTextureWithDescriptor:linearMip offset:0 bytesPerRow:432] == nil);
    assert([linearBuf newTextureWithDescriptor:linearArr offset:0 bytesPerRow:432] == nil);

    RedNaviMTLTexture *fitTex = [RedNaviMTLTexture new];
    fitTex->ttype = MTLTextureType2D; fitTex->w = 108; fitTex->h = 72; fitTex->d = 1;
    fitTex->alen = 1; fitTex->samples = 1; fitTex->levels = 1; fitTex->texel = 4; fitTex->blockDim = 1;
    assert(rn_client_texture_fits(fitTex, 0, 432, 32768));
    fitTex->levels = 7;
    assert(!rn_client_texture_fits(fitTex, 0, 432, 32768));
    fitTex->levels = 1; fitTex->alen = 2;
    assert(!rn_client_texture_fits(fitTex, 0, 432, 65536));
    fitTex->alen = 1; fitTex->d = 2;
    assert(!rn_client_texture_fits(fitTex, 0, 432, 65536));
    fitTex->d = 1; fitTex->samples = 4;
    assert(!rn_client_texture_fits(fitTex, 0, 432, 65536));
}

@interface RNHostFakeGLFunction : NSObject {
@public
    NSUInteger type_;
    NSData *data_;
}
- (NSUInteger)bitcodeType;
- (id)bitcodeData;
@end
@implementation RNHostFakeGLFunction
- (NSUInteger)bitcodeType { return type_; }
- (id)bitcodeData { return data_; }
@end

static void test_display_role_and_quarantine_ledger(void) {
    // ADA-005/006: when RN_CAP_DISPLAY_ROLE_ENFORCED is set, kernel role wins over process name.
    assert(rn_display_role_granted(RN_CAP_DISPLAY_ROLE_ENFORCED | RN_CAP_DISPLAY_ROLE, NO));
    assert(rn_display_role_granted(RN_CAP_DISPLAY_ROLE_ENFORCED | RN_CAP_DISPLAY_ROLE, YES));
    assert(!rn_display_role_granted(RN_CAP_DISPLAY_ROLE_ENFORCED, YES));
    assert(!rn_display_role_granted(RN_CAP_DISPLAY_ROLE_ENFORCED, NO));
    // Legacy v15 kernel without ENFORCED falls back to legacy flag.
    assert(rn_display_role_granted(0u, YES));
    assert(!rn_display_role_granted(0u, NO));

    // ADA-030: tracked, deduplicated, bounded quarantine ledger and DMA-safe reclamation.
    rn_quarantine_reclaim_if_safe(NULL);
    NSObject *cmd = [NSObject new];
    NSObject *tex = [NSObject new];
    assert(rn_quarantine_retain_object(cmd, NO, 0));
    assert(rn_quarantine_retain_object(cmd, NO, 0)); // deduplicated
    assert(rn_quarantine_retain_object(tex, YES, 4096));
    RNQuarantineStats st = rn_quarantine_snapshot();
    assert(st.retainedCommands == 1 && st.retainedTextures == 1 && st.retainedBytes == 4096);

    // Must not reclaim while hardware device is still quarantined.
    assert(rn_quarantine_reclaim_when(NO) == 0);
    st = rn_quarantine_snapshot();
    assert(st.retainedCommands == 1 && st.retainedTextures == 1);

    // Hard cap bounds unbounded retention under repeated concurrent races.
    NSMutableArray *burst = [NSMutableArray array];
    for (size_t i = 0; i < kRNQuarantineMaxObjects + 10; i++) {
        NSObject *o = [NSObject new];
        [burst addObject:o];
        rn_quarantine_retain_object(o, NO, 0);
    }
    st = rn_quarantine_snapshot();
    assert(st.retainedCommands + st.retainedTextures == kRNQuarantineMaxObjects);
    assert(st.droppedOverCap > 0);

    // Once device quarantine clears, all retained objects are reclaimed cleanly.
    assert(rn_quarantine_reclaim_when(YES) == kRNQuarantineMaxObjects);
    st = rn_quarantine_snapshot();
    assert(st.retainedCommands == 0 && st.retainedTextures == 0 && st.retainedBytes == 0);
}

static void test_blit_overlap_and_alignment(void) {
    // ADA-042: verify overlapping 2D/3D self-blit (downward & upward Y/Z) and validation bounds.
    uint8_t pixels[4 * 4 * 4];
    for (unsigned y = 0; y < 4; y++)
        for (unsigned x = 0; x < 4; x++) {
            uint8_t *p = pixels + (y * 4 + x) * 4;
            p[0] = (uint8_t)(y * 16 + x); p[1] = (uint8_t)y; p[2] = (uint8_t)x; p[3] = 0xff;
        }
    // Overlapping downward Y shift: rows [0..2] -> [1..3].
    rn_copy_texture_blocks(pixels, pixels, 0, 0, 0, 4, 4, 0, 1, 0, 4, 4, 4, 3, 1, 4);
    for (unsigned y = 1; y <= 3; y++)
        for (unsigned x = 0; x < 4; x++)
            assert(pixels[(y * 4 + x) * 4] == (uint8_t)((y - 1) * 16 + x));
    // Overlapping upward Y shift: rows [2..3] -> [0..1].
    rn_copy_texture_blocks(pixels, pixels, 0, 2, 0, 4, 4, 0, 0, 0, 4, 4, 4, 2, 1, 4);
    assert(pixels[0] == (uint8_t)(1 * 16 + 0));
    assert(pixels[(1 * 4) * 4] == (uint8_t)(2 * 16 + 0));

    // Overlapping 3D Z shift: slices [0..1] -> [1..2].
    uint8_t vol[3 * 2 * 2 * 4];
    for (unsigned z = 0; z < 3; z++) memset(vol + z * 16, (int)(0x10 + z), 16);
    rn_copy_texture_blocks(vol, vol, 0, 0, 0, 2, 2, 0, 0, 1, 2, 2, 2, 2, 2, 4);
    assert(vol[0] == 0x10 && vol[16] == 0x10 && vol[32] == 0x11);

    // Full rows, but not full slices: only the selected rows may move, even
    // when writing slice 1 would overwrite the source for the next slice.
    uint8_t blocks[3][4][2][8], expected[sizeof(blocks)];
    for (NSUInteger i = 0; i < sizeof(blocks); i++) ((uint8_t *)blocks)[i] = (uint8_t)i;
    memcpy(expected, blocks, sizeof(blocks));
    for (unsigned z = 0; z < 2; z++)
        memcpy(expected + (z + 1) * sizeof(blocks[0]), blocks[z][1], 2 * sizeof(blocks[0][0]));
    rn_copy_texture_blocks((uint8_t *)blocks, (uint8_t *)blocks, 0, 1, 0, 2, 4, 0, 0, 1, 2, 4, 2, 2, 2, 8);
    assert(memcmp(blocks, expected, sizeof(blocks)) == 0);

    // Different slice pitches, same row width. Check padding on both sides.
    uint8_t dst[2][5][2][8];
    memset(dst, 0xcc, sizeof(dst));
    rn_copy_texture_blocks((uint8_t *)dst, (uint8_t *)blocks, 0, 1, 0, 2, 4, 0, 2, 0, 2, 5, 2, 2, 2, 8);
    for (unsigned z = 0; z < 2; z++) {
        uint8_t want[sizeof(dst[0])];
        memset(want, 0xcc, sizeof(want));
        memcpy(want + 2 * sizeof(dst[0][0]), blocks[z][1], 2 * sizeof(dst[0][0]));
        assert(memcmp(dst[z], want, sizeof(want)) == 0);
    }

    // Region bounds and block-alignment validation (pure host, no ICD open).
    assert(!rn_texture_region_fits(MTLOriginMake(2, 0, 0), MTLSizeMake(4, 1, 1), MTLSizeMake(4, 4, 1)));
    assert(rn_texture_region_fits(MTLOriginMake(0, 0, 0), MTLSizeMake(4, 4, 1), MTLSizeMake(4, 4, 1)));
    assert(!rn_texture_region_fits(MTLOriginMake(0, 0, 0), MTLSizeMake(1, 1, 2), MTLSizeMake(4, 4, 1)));
    assert(rn_texture_region_fits(MTLOriginMake(0, 0, 1), MTLSizeMake(2, 2, 2), MTLSizeMake(4, 4, 3)));
}

static void test_default_library_and_gl_carrier_errors(void) {
    // ADA-046: missing, unreadable, and invalid metallib files return nil with NSError.
    NSError *err = nil;
    assert([[RedNaviMTLLibrary alloc] initWithDevice:nil data:[NSData data] error:&err] == nil && err != nil);
    err = nil;
    const char bogus[] = "NOT_MTLB_DATA";
    assert([[RedNaviMTLLibrary alloc] initWithDevice:nil data:[NSData dataWithBytes:bogus length:sizeof(bogus)] error:&err] == nil && err != nil);
    char tmpDir[] = "/tmp/rn_def_lib_XXXXXX";
    assert(mkdtemp(tmpDir) != NULL);
    char unreadable[PATH_MAX];
    snprintf(unreadable, sizeof(unreadable), "%s/default.metallib", tmpDir);
    int fd = open(unreadable, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    assert(fd >= 0 && write(fd, bogus, sizeof(bogus)) == (ssize_t)sizeof(bogus) && close(fd) == 0);
    assert(chmod(unreadable, 0000) == 0);
    if (geteuid() != 0) {
        NSData *unreadableBlob = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:unreadable]];
        assert(unreadableBlob == nil);
    }
    chmod(unreadable, 0600);
    unlink(unreadable);
    rmdir(tmpDir);

    // ADA-047: rn_gl_function rejects non-GL bitcodeType, truncated and unsupported GL requests cleanly.
    NSString *why = nil;
    RNHostFakeGLFunction *wrongType = [RNHostFakeGLFunction new];
    wrongType->type_ = 0;
    wrongType->data_ = [NSData dataWithBytes:"12345678" length:8];
    assert(rn_gl_function(wrongType, nil, &why) == nil && why != nil);

    why = nil;
    RNHostFakeGLFunction *shortReq = [RNHostFakeGLFunction new];
    shortReq->type_ = 1;
    shortReq->data_ = [NSData dataWithBytes:"12" length:2];
    assert(rn_gl_function(shortReq, nil, &why) == nil && why != nil);

    why = nil;
    RNHostFakeGLFunction *badKind = [RNHostFakeGLFunction new];
    badKind->type_ = 1;
    const uint32_t unsupportedKind[2] = {0xdeadbeefu, 0u};
    badKind->data_ = [NSData dataWithBytes:unsupportedKind length:sizeof(unsupportedKind)];
    assert(rn_gl_function(badKind, nil, &why) == nil && why != nil);
}

static unsigned g_stub_opener_calls = 0;
static rn_vk *rn_test_stub_vk_opener(void) {
    g_stub_opener_calls++;
    return NULL;
}

static void test_video_format_config(void) {
    rn_vk_video_codec_t codec;
    assert(rn_cm_codec('hev1', &codec) && codec == RN_VDEC_HEVC);
    assert(!rn_cm_codec('none', &codec));
    NSData *sps = [NSData dataWithBytes:"\x67" length:1];
    NSData *pps = [NSData dataWithBytes:"\x68" length:1];
    const uint8_t avcc[] = {1, 0x64, 0, 0x28, 0xff, 0xe1, 0, 1, 0x67, 1, 0, 1, 0x68};
    assert(!rn_cm_avcc(@[sps], @[], 0xff));
    assert([rn_cm_avcc(@[sps], @[pps], 0xff) isEqualToData:[NSData dataWithBytes:avcc length:sizeof(avcc)]]);

    NSMutableArray<NSData *> *sets[3] = {};
    for (uint8_t i = 0; i < 3; i++) {
        uint8_t type = (32 + i) << 1;
        sets[i] = [NSMutableArray arrayWithObject:[NSData dataWithBytes:&type length:1]];
    }
    NSData *bridge = rn_cm_hvcc(sets, 0xfd, RNVideoToolbox);
    NSData *extension = rn_cm_hvcc(sets, 0xfd, RNMediaExtension);
    const uint8_t *vt = bridge.bytes, *me = extension.bytes;
    assert(bridge.length == 41 && extension.length == 41);
    assert(vt[13] == 0xf0 && vt[15] == 0xfc && vt[16] == 0xfd && vt[17] == 0xf8 && vt[18] == 0xf8);
    for (unsigned i = 0; i < 41; i++) assert(me[i] == (i >= 13 && i <= 18 ? 0 : vt[i]));
    assert(vt[21] == 0xfd && vt[22] == 3 && vt[23] == 0xa0 && vt[29] == 0xa1 && vt[35] == 0xa2);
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
    assert(rn_vt_encode_codec_mask_from_vk_ops(0) == 0);
    assert(rn_vt_encode_codec_mask_from_vk_ops(VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) == RN_VENC_MASK_H264);
    assert(rn_vt_encode_codec_mask_from_vk_ops(VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) == RN_VENC_MASK_HEVC);
    assert(rn_vt_encode_codec_mask_from_vk_ops(VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) == RN_VENC_MASK_AV1);
    uint32_t allEncOps = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                         VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
                         VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR |
                         VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
    assert(rn_vt_encode_codec_mask_from_vk_ops(allEncOps) ==
           (RN_VENC_MASK_H264 | RN_VENC_MASK_HEVC | RN_VENC_MASK_AV1));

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

    // The fragment call stack depth is part of the key.
    if ([d1 respondsToSelector:@selector(setMaxFragmentCallStackDepth:)]) {
        MTLRenderPipelineDescriptor *dDepth = [d1 copy];
        dDepth.maxFragmentCallStackDepth = d1.maxFragmentCallStackDepth + 3;
        assert(![k1 isEqualToData:rn_render_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, dDepth, vs2, fs)]);
    }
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

    // Same descriptor and shaders, differing only in a late function constant.
    NSMutableArray<NSData *> *extraKeys = [NSMutableArray new];
    for (unsigned i = 1; i <= RN_MTL_RENDER_PSO_CACHE_CAP; i++) {
        uint32_t value = i + 1;
        vs2->fcs = @[@{@"index":@0, @"data":[NSData dataWithBytes:&value length:sizeof(value)]}];
        NSData *ek = rn_render_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, d2, vs2, fs);
        RedNaviMTLRenderPipelineState *ep = [RedNaviMTLRenderPipelineState new];
        rn_render_pso_cache_store(ek, ep);
        [extraKeys addObject:ek];
        if (i == RN_MTL_RENDER_PSO_CACHE_CAP - 1) {
            assert(g_render_pso_cache.entries.count == RN_MTL_RENDER_PSO_CACHE_CAP);
            rn_render_pso_cache_store(k2, p1Refl); // replacing a full-cache entry must not evict another
            assert(g_render_pso_cache.entries.count == RN_MTL_RENDER_PSO_CACHE_CAP);
        }
    }
    assert(rn_render_pso_cache_lookup(k1, YES) == p1Refl);
    assert(rn_render_pso_cache_lookup(extraKeys[0], NO) == nil);
    assert(rn_render_pso_cache_lookup(extraKeys[1], NO) != nil);

    // Dead pipelines and null compute pipelines are never cached.
    RedNaviMTLRenderPipelineState *dead = [RedNaviMTLRenderPipelineState new];
    dead->dead = YES;
    NSData *deadKey = [NSData dataWithBytes:"dead" length:4];
    rn_render_pso_cache_store(deadKey, dead);
    assert(rn_render_pso_cache_lookup(deadKey, NO) == nil);

    NSData *ck1 = rn_compute_pso_cache_key(nil, (rn_vk *)(uintptr_t)0x1234, fs, @"CompPass", 256, (MTLSize){0}, NO, NO);
    RedNaviMTLComputePipelineState *cpEmpty = [RedNaviMTLComputePipelineState new];
    rn_compute_pso_cache_store(ck1, cpEmpty);
    assert(rn_compute_pso_cache_lookup(ck1, NO) == nil);
    RedNaviMTLComputePipelineState *cpOk = [RedNaviMTLComputePipelineState new];
    cpOk->c = (rn_vk_compute *)(uintptr_t)0x1;
    rn_compute_pso_cache_store(ck1, cpOk);
    assert(rn_compute_pso_cache_lookup(ck1, NO) == cpOk);
    assert(!rn_compute_pso_cache_lookup(ck1, YES));
    cpOk->hasReflBindings = YES;
    rn_compute_pso_cache_store(ck1, cpOk);
    assert(rn_compute_pso_cache_lookup(ck1, YES) == cpOk);
    // A concurrent ordinary build that finishes later must preserve reflection.
    rn_render_pso_cache_store(k2, p1);
    assert(rn_render_pso_cache_lookup(k1, YES) == p1Refl);
    RedNaviMTLComputePipelineState *late = [RedNaviMTLComputePipelineState new];
    late->c = (rn_vk_compute *)(uintptr_t)1;
    rn_compute_pso_cache_store(ck1, late);
    assert(rn_compute_pso_cache_lookup(ck1, YES) == cpOk);

    // Recency belongs to the key. Reusing one pipeline under many keys must
    // not promote all of them or let mutable caller keys corrupt the list.
    NSMutableData *mutableKey = [NSMutableData dataWithLength:sizeof(unsigned)];
    NSMutableArray<NSData *> *keys = [NSMutableArray new];
    for (unsigned i = 0; i < RN_MTL_COMPUTE_PSO_CACHE_CAP; i++) {
        memcpy(mutableKey.mutableBytes, &i, sizeof(i));
        [keys addObject:[mutableKey copy]];
        if (i == RN_MTL_COMPUTE_PSO_CACHE_CAP - 1) assert(rn_compute_pso_cache_lookup(ck1, YES) == cpOk);
        rn_compute_pso_cache_store(mutableKey, late);
    }
    assert(!rn_compute_pso_cache_lookup(keys[0], NO));
    assert(rn_compute_pso_cache_lookup(keys[1], NO) == late);
    assert(rn_compute_pso_cache_lookup(ck1, YES) == cpOk);
    cpOk->c = late->c = NULL;
    rn_clear_pso_caches();
    assert(!g_compute_pso_cache.oldest && !g_compute_pso_cache.newest);

    // Concurrent lookups, clears, replacements and evictions. No entry may
    // point at a different key even when a victim node gets reused.
    dispatch_apply(8, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t worker) {
        for (unsigned i = 0; i < 2048; i++) @autoreleasepool {
            unsigned n = (i * 17u + worker * 97u) % 1536u;
            NSData *key = [NSData dataWithBytes:&n length:sizeof(n)];
            RedNaviMTLRenderPipelineState *state = [RedNaviMTLRenderPipelineState new];
            state->names[0] = @(n).stringValue;
            rn_render_pso_cache_store(key, state);
            RedNaviMTLRenderPipelineState *hit = rn_render_pso_cache_lookup(key, NO);
            assert(!hit || [hit->names[0] isEqual:state->names[0]]);
            if (worker == 0 && i % 512 == 0) rn_clear_pso_caches();
        }
    });
    NSUInteger count = 0;
    RNPSOEntry *prev = nil;
    for (RNPSOEntry *node = g_render_pso_cache.oldest; node; node = node->newer) {
        assert(node->older == prev && g_render_pso_cache.entries[node->key] == node);
        prev = node;
        assert(++count <= RN_MTL_RENDER_PSO_CACHE_CAP);
    }
    assert(prev == g_render_pso_cache.newest && count == g_render_pso_cache.entries.count);
    rn_clear_pso_caches();
}

enum { RNBenchSamples = 31, RNBenchWarmup = 4 };

static void bench_percentiles(const char *label, uint64_t *times, unsigned iterations) {
    qsort_b(times, RNBenchSamples, sizeof(*times), ^int(const void *a, const void *b) {
        uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
        return (x > y) - (x < y);
    });
    printf(" %s=%.3f/%.3f", label, times[RNBenchSamples / 2] / (1000.0 * iterations),
           times[RNBenchSamples * 95 / 100] / (1000.0 * iterations));
}

// The compositor doesn't necessarily exercise all five switches. Keep the
// image cache smaller than the large image so only its allocation can hit.
static int probe_perf_switches(rn_vk *vk) {
    enum { Side = 256, Area = 128, Bytes = 1 << 20, Samples = 101 };
    rn_vk_image *target = rn_vk_image_create(vk, RN_VK_BGRA8, Side, Side);
    // Binding the target selects the scratch path. The solid fragment shader
    // does not read it, so disabling scratch never creates a feedback loop.
    const rn_vk_binding binding = {.kind = RN_VK_SAMPLED_IMAGE, .count = 1};
    const rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv),
        .fs = (const uint32_t *)draw_frag_spv, .fs_bytes = sizeof(draw_frag_spv),
        .nfbind = 1, .fbinds = &binding, .topology = 3, .ntargets = 1,
        .target_formats = {RN_VK_BGRA8}, .blend = {{.write_mask = 15}}};
    rn_vk_render *pipe = rn_vk_render_create(vk, &desc);
    const rn_vk_arg arg = {.image = target};
    const rn_vk_target color = {.image = target, .clear = 1, .color = {0, 0, 1, 1}};
    const rn_vk_pass_extra partial = {.render_area_w = Area, .render_area_h = Area};
    int ok = target && pipe;
    for (unsigned i = 0; ok && i < RNBenchWarmup + Samples; i++) {
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        rn_vk_buffer *b = rn_vk_buffer_create(vk, Bytes);
        if (!b) { ok = 0; break; }
        memset(rn_vk_buffer_contents(b), (int)i, Bytes);
        rn_vk_buffer_destroy(vk, b);
        const uint64_t buffered = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        rn_vk_image *small = rn_vk_image_create_private_swizzle(vk, RN_VK_BGRA8, 128, 128, 1, 1, 1, 1, RN_IMAGE_2D, NULL);
        if (!small) { ok = 0; break; }
        rn_vk_image_destroy(vk, small);
        const uint64_t cached = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        rn_vk_image *large = rn_vk_image_create_private_swizzle(vk, RN_VK_BGRA8, 2048, 2112, 1, 1, 1, 1, RN_IMAGE_2D, NULL);
        if (!large) { ok = 0; break; }
        rn_vk_image_destroy(vk, large);
        const uint64_t pooled = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const rn_vk_draw draw = {.pipe = pipe, .fargs = &arg, .vertex_count = 3, .instance_count = 1,
            .has_viewport = 1, .viewport = {0, 0, Area, Area, 0, 1},
            .has_scissor = 1, .scissor = {0, 0, (i & 1) ? Area : 48, Area}};
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
        if (!batch) { ok = 0; break; }
        if (rn_vk_render_pass_ex(batch, &color, 1, NULL, i ? &partial : NULL, &draw, 1)) {
            rn_vk_render_batch_abort(batch);
            ok = 0;
            break;
        }
        if (rn_vk_render_batch_finish(batch)) { ok = 0; break; }
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint32_t *px = rn_vk_image_staging(target);
        ok = px && px[112 * Side + 16] == 0xffff0000u && px[Side * Side - 1] == 0xff0000ffu &&
             px[112 * Side + 80] == ((i & 1) ? 0xffff0000u : 0xff0000ffu);
        if (ok && i >= RNBenchWarmup)
            fprintf(stderr, "rn_switch_sample pid=%d sample=%u buffer=%llu image=%llu memory=%llu pass=%llu\n",
                    getpid(), i - RNBenchWarmup, buffered - start, cached - buffered, pooled - cached, end - pooled);
    }
    if (!ok) fprintf(stderr, "switch probe allocation, submission or pixel check failed: %s\n", rn_vk_last_error(vk));
    if (pipe) rn_vk_render_destroy(vk, pipe);
    if (target) rn_vk_image_destroy(vk, target);
    return ok ? 0 : 1;
}

// Hold all states outside the cache: time lookup and eviction, not pipeline
// compilation, object destruction, or Vulkan. Vary only a late function constant.
static void bench_pso_cache(BOOL render, unsigned n) {
    enum { Batch = 128 };
    const BOOL full = n == (render ? RN_MTL_RENDER_PSO_CACHE_CAP : RN_MTL_COMPUTE_PSO_CACHE_CAP);
    rn_clear_pso_caches();
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.label = @"AnimPass";
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    RedNaviMTLFunction *v = [RedNaviMTLFunction new], *f = [RedNaviMTLFunction new];
    v->name = @"vert_main"; v->type = MTLFunctionTypeVertex;
    v->bitcode = [@"vertex-input" dataUsingEncoding:NSUTF8StringEncoding];
    f->name = render ? @"frag_main" : @"kernel";
    f->type = render ? MTLFunctionTypeFragment : MTLFunctionTypeKernel;
    f->bitcode = [@"function-input" dataUsingEncoding:NSUTF8StringEncoding];
    NSMutableArray *keys = [NSMutableArray new], *states = [NSMutableArray new], *constants = [NSMutableArray new];
    NSMutableSet *hashes = [NSMutableSet new];
    NSData *(^keyFor)(rn_vk *) = ^(rn_vk *vk) {
        return render ? rn_render_pso_cache_key(nil, vk, desc, v, f) :
            rn_compute_pso_cache_key(nil, vk, f, @"CompPass", 256, (MTLSize){0}, NO, NO);
    };
    void (^save)(NSData *, id) = ^(NSData *k, id p) {
        if (render) rn_render_pso_cache_store(k, p);
        else rn_compute_pso_cache_store(k, p);
    };
    id (^find)(NSData *) = ^id(NSData *k) {
        return render ? rn_render_pso_cache_lookup(k, NO) : rn_compute_pso_cache_lookup(k, NO);
    };
    rn_vk *tag = (rn_vk *)(uintptr_t)0x1234;
    for (unsigned i = 0; i < n + RNBenchWarmup + RNBenchSamples; i++) {
        f->fcs = @[@{@"index":@0, @"data":[NSData dataWithBytes:&i length:sizeof(i)]}];
        [constants addObject:f->fcs];
        NSData *key = keyFor(tag);
        [keys addObject:key];
        if (render) [states addObject:[RedNaviMTLRenderPipelineState new]];
        else {
            RedNaviMTLComputePipelineState *p = [RedNaviMTLComputePipelineState new];
            p->c = (rn_vk_compute *)(uintptr_t)1; // sentinel, removed before deallocation
            [states addObject:p];
        }
        if (i < n) {
            [hashes addObject:@([[key copy] hash])];
            save(key, states[i]);
        }
    }
    if (n == 1) {
        NSData *digest = rn_archive_digest(keyFor(NULL), render ? 2 : 1);
        printf("%s archive digest: ", render ? "render" : "compute");
        for (NSUInteger j = 0; j < digest.length; j++) printf("%02x", ((const uint8_t *)digest.bytes)[j]);
        puts("");
    }
    uint64_t hit[RNBenchSamples], miss[RNBenchSamples], rebuild[RNBenchSamples], evict[RNBenchSamples];
    for (int k = -RNBenchWarmup; k < RNBenchSamples; k++) @autoreleasepool {
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned j = 0; j < Batch; j++) {
            unsigned i = (j * 73 + (k + RNBenchWarmup) * 137) % n;
            assert(find(keys[i]) == states[i]);
        }
        uint64_t a = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned j = 0; j < Batch; j++) assert(!find(keys[n]));
        uint64_t b = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned j = 0; j < Batch; j++) {
            unsigned i = (j * 73 + (k + RNBenchWarmup) * 137) % n;
            f->fcs = constants[i];
            assert(find(keyFor(tag)) == states[i]);
        }
        uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (k >= 0) { hit[k] = a - start; miss[k] = b - a; rebuild[k] = end - b; }
    }
    if (full) for (int k = -RNBenchWarmup; k < RNBenchSamples; k++) {
        unsigned i = n + RNBenchWarmup + k;
        NSData *key = keys[i];
        id value = states[i];
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        save(key, value);
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (k >= 0) evict[k] = elapsed;
        assert((render ? g_render_pso_cache.entries.count : g_compute_pso_cache.entries.count) == n && find(key) == value);
    }
    printf("%s n=%u hashes=%lu", render ? "render" : "compute", n, (unsigned long)hashes.count);
    bench_percentiles("hit", hit, Batch);
    bench_percentiles("miss", miss, Batch);
    bench_percentiles("key+hit", rebuild, Batch);
    if (full) bench_percentiles("eviction", evict, 1);
    puts("");
    if (!render) for (RedNaviMTLComputePipelineState *p in states) p->c = NULL;
    rn_clear_pso_caches();
}

static size_t rn_test_desc_spv(uint32_t *w, BOOL arrayA, BOOL scalarB, BOOL runtimeC) {
    size_t n = 0;
    w[n++] = 0x07230203u; w[n++] = 0x00010000u; w[n++] = 0; w[n++] = 40; w[n++] = 0;
    const uint32_t head[] = {
        (4u << 16) | 21u, 1u, 32u, 0u,          // %1 = OpTypeInt 32 0
        (4u << 16) | 43u, 1u, 2u, 3u,           // %2 = OpConstant %1 3
        (4u << 16) | 28u, 3u, 1u, 2u,           // %3 = OpTypeArray %1 %2
        (4u << 16) | 32u, 4u, 0u, 3u,           // %4 = OpTypePointer UniformConstant %3
        (4u << 16) | 32u, 5u, 0u, 1u,           // %5 = OpTypePointer UniformConstant %1
        (3u << 16) | 29u, 6u, 1u,               // %6 = OpTypeRuntimeArray %1
        (4u << 16) | 32u, 7u, 0u, 6u};          // %7 = OpTypePointer UniformConstant %6
    memcpy(w + n, head, sizeof(head)); n += sizeof(head) / 4;
    struct { BOOL on; uint32_t type, id, set, binding; } vars[3] = {
        {arrayA, 4, 10, 0, 2}, {scalarB, 5, 11, 1, 2}, {runtimeC, 7, 12, 0, 5}};
    for (int i = 0; i < 3; i++) {
        if (!vars[i].on) continue;
        w[n++] = (4u << 16) | 71u; w[n++] = vars[i].id; w[n++] = 34u; w[n++] = vars[i].set;
        w[n++] = (4u << 16) | 71u; w[n++] = vars[i].id; w[n++] = 33u; w[n++] = vars[i].binding;
        w[n++] = (4u << 16) | 59u; w[n++] = vars[i].type; w[n++] = vars[i].id; w[n++] = 0u;
    }
    return n * 4;
}

static void test_stage_bindings(void) {
    rn_vk_render_batch *batch = (rn_vk_render_batch *)&testUploadCount;
    RNUploadCache cache = {0};
    rn_vk_arg args[RN_VK_MAX_BINDINGS] = {0};
    RNDispatch *dispatch = [RNDispatch new];
    dispatch->bytesAt[5] = [NSMutableData dataWithLength:129];
    const void *src = dispatch->bytesAt[5].bytes;
    const unsigned kind = RN_VK_BUFFER, index = 5;
    rn_vk_push_slot slot = {.slot_index = index};
    testUploadCount = 0;
    // Large constants bypass the cache. Raw setBytes takes precedence over NSData.
    for (int i = 0; i < 2; i++)
        assert(!rn_bind_push_slot_compute_args(NULL, batch, 1, &slot, dispatch, args, nil, &cache));
    assert(testUploadCount == 2 && args[0].range == 129);
    dispatch->bytesPtr[index] = src;
    for (unsigned i = 0; i < 9; i++) {
        dispatch->bytesLen[index] = 128 - i;
        assert(!rn_bind_push_slot_compute_args(NULL, batch, 1, &slot, dispatch, args, nil, &cache));
        assert(args[0].push_local && args[0].range == 128 - i && args[0].offset == 16 * (3 + i));
    }
    // A descriptor reuses the cached slice, clears push state and sees eviction of the oldest entry.
    dispatch->hasMasks = YES;
    dispatch->bytesMask = 1u << index;
    for (unsigned len = 127; len <= 128; len++) {
        dispatch->bytesLen[index] = len;
        assert(!rn_bind_dispatch_args(NULL, batch, dispatch, NULL, 1, &kind, &index, NULL, args, nil, &cache));
        assert(!args[0].push_local && args[0].range == len && args[0].offset == (len == 127 ? 64 : 192));
    }
    dispatch->bytesLen[index] = 0;
    assert(!rn_bind_dispatch_args(NULL, batch, dispatch, NULL, 1, &kind, &index, NULL, args, nil, &cache));
    assert(args[0].range == 1 && !args[0].push_local);
    assert(!rn_bind_push_slot_compute_args(NULL, batch, 1, &slot, dispatch, args, nil, &cache));
    assert(args[0].range == 0 && args[0].push_local && testUploadCount == 13);

    RNDraw draw = {0};
    RNMeshStageState *mesh = [RNMeshStageState new];
    draw.meshState = mesh;
    rn_vk_push_slot slots[5];
    for (unsigned i = 0; i < 5; i++) {
        slots[i] = (rn_vk_push_slot){.stage = i, .slot_index = index};
        if (i < 2) {
            draw.bytesMask[i] = mesh->bytesMask[i] = 1u << index;
            draw.bytesPtr[i][index] = mesh->bytesPtr[i][index] = src;
            draw.bytesLen[i][index] = i + 1;
            mesh->bytesLen[i][index] = i + 3;
        }
    }
    memset(args, 0xff, sizeof(args));
    assert(!rn_bind_push_slot_render_args(NULL, batch, 5, slots, &draw, args, nil, &cache));
    for (unsigned i = 0; i < 4; i++)
        assert(args[i].push_local && args[i].range == i + 1 && args[i].buffer == src && !args[i].image);
    assert(!args[4].buffer && !args[4].range && !args[4].push_local);
    draw.meshState = nil;
    assert(!rn_bind_push_slot_render_args(NULL, batch, 1, &slots[2], &draw, args, nil, &cache));
    assert(!args[0].buffer && !args[0].offset && !args[0].push_local);
}

static void test_render_constants(void) {
    __weak RedNaviMTLRenderPipelineState *observed;
    RNRenderPass *pass = [RNRenderPass new];
    @autoreleasepool {
        RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
        observed = p;
        rn_pass_retain(pass, p);
        uint32_t data[2] = {7, 9};
        for (unsigned st = 0; st < 2; st++) {
            uint32_t words[] = {0x07230203, 0x00010300, 0, 8, 0,
                (4u << 16) | 71, 3, 34, st, (4u << 16) | 71, 3, 33, 2,
                (4u << 16) | 32, 1, 12, 2, (4u << 16) | 59, 1, 3, 12};
            p->spv[st] = [NSData dataWithBytes:words length:sizeof(words)];
            rn_air_compute_resources res = {0};
            unsigned n = 0;
            assert(!rn_append_render_constants(p, st, &res, &n) && !n);
            res.binding = 2;
            res.size = sizeof(uint32_t);
            assert(rn_append_render_constants(p, st, &res, &n));
            res.data = &data[st];
            res.mip_count = 1;
            assert(rn_append_render_constants(p, st, &res, &n));
            res.mip_count = 0;
            res.size = (64u << 20) + 1;
            assert(rn_append_render_constants(p, st, &res, &n));
            res.size = sizeof(uint32_t);
            n = RN_VK_MAX_BINDINGS;
            assert(rn_append_render_constants(p, st, &res, &n) && n == RN_VK_MAX_BINDINGS);
            n = 0;
            words[8] = 1 - st;
            p->spv[st] = [NSData dataWithBytes:words length:sizeof(words)];
            assert(rn_append_render_constants(p, st, &res, &n));
            words[8] = st;
            words[20] = 0;
            p->spv[st] = [NSData dataWithBytes:words length:sizeof(words)];
            assert(rn_append_render_constants(p, st, &res, &n));
            words[20] = 12;
            p->spv[st] = [NSData dataWithBytes:words length:sizeof(words)];
            assert(!rn_append_render_constants(p, st, &res, &n) && n == 1);
            assert(rn_append_render_constants(p, st, &res, &n) && n == 1);
            assert(!rn_descriptors_ok(st, words, sizeof(words), p->binds[st], n));
            assert(p->binds[st][0].kind == RN_VK_BUFFER && p->binds[st][0].binding == 2);
            assert((p->binds[st][0].metal_index & 0xffffu) >= RN_MTL_MAX_BUFFERS);
            rn_vk_arg arg = {0};
            // Only the pointer identity is consumed by this synthetic binding.
            rn_vk_buffer *token = (rn_vk_buffer *)(void *)&data[st];
            const RNStageBindings bindings = {0};
            NSString *why = rn_bind_args(NULL, NULL, n, p->kind[st], p->mi[st], p->count[st],
                                         &bindings, &arg, nil, token, NULL, NO);
            assert(!why && arg.buffer == token && !arg.offset);
        }
        rn_clear_pso_caches();
    }
    assert(observed != nil);
    pass = nil;
    assert(observed == nil);
    puts("Metal graphics constant descriptors, draw arguments and pass retention: PASS");
}

static void test_descriptor_array_reflection(void) {
    uint32_t spv[128];
    const size_t all = rn_test_desc_spv(spv, YES, YES, YES);
    rn_air_descriptor d[8];
    assert(rn_air_spirv_descriptors(spv, all, d, 8) == 3);
    assert(d[0].set == 0 && d[0].binding == 2 && d[0].count == 3);
    assert(d[1].set == 1 && d[1].binding == 2 && d[1].count == 1);
    assert(d[2].set == 0 && d[2].binding == 5 && d[2].count == 0);

    rn_air_kernel_info info;
    memset(&info, 0, sizeof(info));
    info.binding_count = 3;
    info.bindings[0] = (rn_air_binding){.metal_index = 0, .binding = 2, .kind = RN_AIR_TEXTURE, .dim = 1};
    info.bindings[1] = (rn_air_binding){.metal_index = 1, .binding = 5, .kind = RN_AIR_TEXTURE, .dim = 1};
    info.bindings[2] = (rn_air_binding){.metal_index = 2, .binding = 9, .kind = RN_AIR_TEXTURE, .dim = 1};
    NSArray<RedNaviMTLBinding *> *vs = rn_build_reflection_bindings(0, NO, &info, spv, all, NULL);
    assert(vs.count == 3 && vs[0].arrayLength == 3 && vs[1].arrayLength == 1 && vs[2].arrayLength == 1);
    NSArray<RedNaviMTLBinding *> *fs = rn_build_reflection_bindings(1, NO, &info, spv, all, NULL);
    assert(fs.count == 3 && fs[0].arrayLength == 1);

    rn_vk_binding binds[2] = {{.binding = 2, .kind = RN_VK_SAMPLED_IMAGE, .count = 3}, {.binding = 9, .kind = RN_VK_SAMPLED_IMAGE, .count = 1}};
    const size_t onlyA = rn_test_desc_spv(spv, YES, NO, NO);
    assert(!rn_descriptors_ok(0, spv, onlyA, binds, 2));
    assert(rn_descriptors_ok(1, spv, onlyA, binds, 2) != nil);
    binds[0].count = 2;
    assert(rn_descriptors_ok(0, spv, onlyA, binds, 2) != nil);
    binds[0].count = 3;
    const size_t onlyB = rn_test_desc_spv(spv, NO, YES, NO);
    assert(rn_descriptors_ok(0, spv, onlyB, binds, 2) != nil);   // set 1 binding 2 is not bound by a vertex stage that has binding 2 in set 0
    assert(!rn_descriptors_ok(1, spv, onlyB, binds, 2));
    rn_vk_binding input[1] = {{.binding = 2, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1}};
    assert(rn_descriptors_ok(1, spv, onlyB, input, 1) != nil);   // an input attachment lives in set 3 only

    const size_t onlyC = rn_test_desc_spv(spv, NO, NO, YES);
    rn_vk_binding rt[1] = {{.binding = 5, .kind = RN_VK_SAMPLED_IMAGE, .count = 1}};
    unsigned counts[1] = {0};
    assert(rn_apply_spv_counts(0, spv, onlyC, rt, counts, 1) != nil);
    assert(rn_descriptors_ok(0, spv, onlyC, rt, 1) != nil);

    const size_t one = rn_test_desc_spv(spv, YES, NO, NO);
    rn_vk_binding apply[1] = {{.binding = 2, .kind = RN_VK_SAMPLED_IMAGE, .count = 1}};
    assert(!rn_apply_spv_counts(0, spv, one, apply, counts, 1) && apply[0].count == 3 && counts[0] == 3);
    apply[0].kind = RN_VK_STATIC_SAMPLER;
    assert(rn_apply_spv_counts(0, spv, one, apply, counts, 1) != nil);
}

static RedNaviMTLCommandBuffer *rn_test_command_buffer(void);
static MTLRenderPassDescriptor *rn_test_attachmentless(NSUInteger w, NSUInteger h);

// The whole-level blit overloads follow the SDK: the matching first mip of either texture, the least of the remaining levels and slices, and a bad request leaves no partial sequence.
static RedNaviMTLTexture *rn_test_mip_texture(NSUInteger w, NSUInteger h, NSUInteger levels, NSUInteger slices, MTLPixelFormat pf, NSUInteger samples) {
    RedNaviMTLTexture *t = [RedNaviMTLTexture new];
    t->w = w; t->h = h; t->d = 1; t->levels = levels; t->alen = slices; t->pf = pf; t->samples = samples; t->ttype = slices > 1 ? MTLTextureType2DArray : MTLTextureType2D;
    return t;
}

// Which samplers a module compares with (rn_air_spirv_compare_samplers), on hand-built instruction streams: a direct use, one through a function parameter, a sampler that is only
// sampled plainly, an array element, a value that cannot be traced, and broken framing. Type ids are not looked at by the scan.
static size_t compare_scan_emit(uint32_t *w, size_t n, unsigned op, unsigned count, const uint32_t *operands) {
    w[n++] = ((uint32_t)count << 16) | op;
    for (unsigned i = 0; i + 1 < count; i++) w[n++] = operands[i];
    return n;
}
#define CS(op, ...) do { const uint32_t o_[] = {__VA_ARGS__}; n = compare_scan_emit(w, n, op, (unsigned)(sizeof(o_) / sizeof(o_[0])) + 1, o_); } while (0)
static void test_compare_sampler_scan(void) {
    uint32_t w[256];
    rn_air_descriptor d[4];
    size_t n = 0;
    w[n++] = 0x07230203u; w[n++] = 0x00010300u; w[n++] = 0; w[n++] = 60; w[n++] = 0;
    CS(71, 5, 34, 0);  CS(71, 5, 33, 7);        // %5: the compared sampler, set 0 binding 7
    CS(71, 6, 34, 0);  CS(71, 6, 33, 9);        // %6: a sampler only sampled plainly
    CS(71, 7, 34, 0);  CS(71, 7, 33, 3);        // %7: the image
    CS(71, 8, 34, 1);  CS(71, 8, 33, 2);        // %8: an array of samplers, compared through a function
    CS(59, 1, 5, 0); CS(59, 1, 6, 0); CS(59, 1, 7, 0); CS(59, 1, 8, 0);
    const size_t globals = n;
    CS(54, 1, 30, 0, 1);                        // the helper: its second parameter is the sampler it compares with
    CS(55, 1, 31); CS(55, 1, 32);
    CS(86, 1, 33, 31, 32);                      // OpSampledImage image, sampler
    CS(90, 1, 34, 33, 2, 2, 2, 2);              // OpImageSampleDrefExplicitLod
    CS(56);
    CS(54, 1, 10, 0, 1);
    CS(61, 1, 11, 7);                           // the image
    CS(61, 1, 12, 5);                           // sampler %5
    CS(86, 1, 13, 11, 12);
    CS(89, 1, 14, 13, 2, 2);                    // OpImageSampleDrefImplicitLod: %5 compares
    CS(61, 1, 15, 6);
    CS(86, 1, 16, 11, 15);
    CS(88, 1, 17, 16, 2, 2, 2);                 // OpImageSampleExplicitLod: %6 does not
    CS(65, 1, 18, 8, 2);                        // element of the array %8
    CS(61, 1, 19, 18);
    CS(83, 1, 20, 19);                          // a copy of it
    CS(57, 1, 21, 30, 11, 20);                  // the helper called with it
    CS(56);
    const size_t all = n;
    assert(rn_air_spirv_compare_samplers(w, all * 4, d, 4) == 2);
    assert(d[0].set == 1 && d[0].binding == 2 && d[1].set == 0 && d[1].binding == 7);   // in the order of the comparisons: the helper's (through its parameter) comes first
    assert(rn_air_spirv_compare_samplers(w, all * 4, d, 1) == (unsigned)-1);          // more than the caller can take
    assert(rn_air_spirv_compare_samplers(w, globals * 4, d, 4) == 0);                 // no comparison at all
    assert(rn_air_spirv_compare_samplers(w, all * 4 - 8, d, 4) == (unsigned)-1);      // the last call cut short
    // a comparison whose sampled image comes from nowhere the scan follows: unknown, never a guess
    n = all;
    CS(54, 1, 40, 0, 1);
    CS(89, 1, 41, 50, 2, 2);
    CS(56);
    assert(rn_air_spirv_compare_samplers(w, n * 4, d, 4) == (unsigned)-1);
    // a parameter of a function that one call feeds from something untraceable
    n = all;
    CS(54, 1, 42, 0, 1);
    CS(57, 1, 43, 30, 11, 51);
    CS(56);
    assert(rn_air_spirv_compare_samplers(w, n * 4, d, 4) == (unsigned)-1);
    w[3] = 0;                                                                          // no id bound
    assert(rn_air_spirv_compare_samplers(w, all * 4, d, 4) == (unsigned)-1);
    w[3] = 60;

    // the marks a pipeline keeps: the app's samplers get their use, a constexpr sampler compares exactly where the module does
    rn_vk_binding binds[4] = {{.binding = 7, .kind = RN_VK_SAMPLER}, {.binding = 9, .kind = RN_VK_SAMPLER}, {.binding = 7, .kind = RN_VK_STATIC_SAMPLER}, {.binding = 9, .kind = RN_VK_STATIC_SAMPLER}};
    rn_vk_sampler_desc sds[4];
    memset(sds, 0, sizeof(sds));
    rn_air_binding known = {.kind = RN_AIR_STATIC_SAMPLER, .dim = RN_AIR_SAMPLER_EXT | 6u | (8u << 4) | (2u << 9)}, unknown = {.kind = RN_AIR_STATIC_SAMPLER};
    sds[2] = rn_static_sampler_desc(&known); sds[3] = rn_static_sampler_desc(&known);
    assert(sds[2].compare_op == 6 && sds[2].max_anisotropy == 8.0f && sds[2].reduction_mode == 2 && !sds[2].compare_enable);
    binds[2].sampler = &sds[2]; binds[3].sampler = &sds[3];
    unsigned kind[4] = {RN_VK_SAMPLER, RN_VK_SAMPLER, RN_VK_STATIC_SAMPLER, RN_VK_STATIC_SAMPLER};
    rn_mark_sampler_use(0, w, all * 4, binds, sds, kind, 4);
    assert(kind[0] == (RN_VK_SAMPLER | (RN_SAMPLER_USE_COMPARE << 8)) && kind[1] == (RN_VK_SAMPLER | (RN_SAMPLER_USE_PLAIN << 8)));
    assert(kind[2] == RN_VK_STATIC_SAMPLER && sds[2].compare_enable == 1 && sds[2].compare_op == 6);
    assert(sds[3].compare_enable == 0 && sds[3].compare_op == 0);
    sds[2] = rn_static_sampler_desc(&unknown);                                         // a translator that does not report the function: compared with Never, not left off
    assert(sds[2].compare_op == UINT32_MAX);
    rn_mark_sampler_use(0, w, all * 4, binds, sds, kind, 4);
    assert(sds[2].compare_enable == 1 && sds[2].compare_op == 0);
    unsigned other[1] = {RN_VK_SAMPLER};                                               // the same binding number in another set is another sampler
    rn_mark_sampler_use(1, w, all * 4, binds, sds, other, 1);
    assert(other[0] == (RN_VK_SAMPLER | (RN_SAMPLER_USE_PLAIN << 8)));
    unsigned lost[2] = {RN_VK_SAMPLER, RN_VK_STATIC_SAMPLER};                          // an untraceable module: the app's sampler is unmarked, the constexpr one does not compare
    rn_vk_binding lostBinds[2] = {{.binding = 7, .kind = RN_VK_SAMPLER}, {.binding = 9, .kind = RN_VK_STATIC_SAMPLER}};
    rn_vk_sampler_desc lostSds[2];
    memset(lostSds, 0, sizeof(lostSds));
    lostSds[1] = rn_static_sampler_desc(&known);
    lostBinds[1].sampler = &lostSds[1];
    rn_mark_sampler_use(0, w, all * 4 - 8, lostBinds, lostSds, lost, 2);
    assert(lost[0] == RN_VK_SAMPLER && lostSds[1].compare_enable == 0 && lostSds[1].compare_op == 0);
}
#undef CS

// MTLCommandBufferErrorOptionEncoderExecutionStatus: the error of a failed command buffer carries one info per encoder, in the order they were made, with the label, the
// signposts and a state told from where the command buffer first failed. Without the option the error has no such key. No Vulkan is involved here.
static void test_encoder_execution_status(void) {
    RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
    MTLCommandBufferDescriptor *desc = [MTLCommandBufferDescriptor new];
    desc.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
    RedNaviMTLCommandBuffer *cb = (id)[(id<MTLCommandQueue>)queue commandBufferWithDescriptor:desc];
    assert(cb && cb.errorOptions == MTLCommandBufferErrorOptionEncoderExecutionStatus && cb.error == nil);
    id<MTLLogContainer> logs = cb.logs;
    assert(logs);
    for (id log in logs) { (void)log; assert(0); }                                   // no shader validation: never a log

    id<MTLBlitCommandEncoder> first = [cb blitCommandEncoder];
    first.label = @"first";
    [first insertDebugSignpost:@"upload"];
    [first endEncoding];
    id<MTLComputeCommandEncoder> second = [cb computeCommandEncoder];
    [second insertDebugSignpost:@"a"];
    [second insertDebugSignpost:@"b"];
    [second dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];   // no pipeline state: refused while encoding
    second.label = @"second";
    [second endEncoding];
    id<MTLParallelRenderCommandEncoder> third = [cb parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(8, 8)];
    third.label = @"third";
    [third insertDebugSignpost:@"draws"];
    [[third renderCommandEncoder] endEncoding];                                      // a child makes no info of its own
    [third endEncoding];
    assert(cb.status == MTLCommandBufferStatusError);
    NSArray<id<MTLCommandBufferEncoderInfo>> *infos = cb.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
    assert(infos.count == 3 && cb.error.userInfo[NSLocalizedDescriptionKey]);
    assert([infos[0].label isEqualToString:@"first"] && [infos[0].debugSignposts isEqualToArray:@[@"upload"]] && infos[0].errorState == MTLCommandEncoderErrorStatePending);
    assert([infos[1].label isEqualToString:@"second"] && [infos[1].debugSignposts isEqualToArray:(@[@"a", @"b"])] && infos[1].errorState == MTLCommandEncoderErrorStateFaulted);
    assert([infos[2].label isEqualToString:@"third"] && [infos[2].debugSignposts isEqualToArray:@[@"draws"]] && infos[2].errorState == MTLCommandEncoderErrorStatePending);

    // the states of a failure while running, from the records each encoder added: [0,2) [2,3) [3,5) [5,6), and an encoder that added none
    RedNaviMTLCommandBuffer *run = (id)[(id<MTLCommandQueue>)queue commandBufferWithDescriptor:desc];
    const NSUInteger ranges[5][2] = {{0, 2}, {2, 3}, {3, 5}, {5, 6}, {6, 6}};
    for (int i = 0; i < 5; i++) {
        RNEncoderInfo *info = [run beginEncoderInfo];
        [run endEncoderInfo:info label:[NSString stringWithFormat:@"e%d", i]];
        info->first = ranges[i][0]; info->end = ranges[i][1];
    }
    for (int i = 0; i < 6; i++) [run->records addObject:[NSNull null]];
    [run fail:@"test"];                                                             // captured as an encoding failure with no encoder open
    MTLCommandEncoderErrorState (^stateOf)(NSUInteger) = ^MTLCommandEncoderErrorState(NSUInteger i) { return [run encoderInfoStates][i]->state; };
    for (NSUInteger i = 0; i < 5; i++) assert(stateOf(i) == MTLCommandEncoderErrorStatePending);
    run->failPhase = 1;                                                             // committed, failed before the first record
    for (NSUInteger i = 0; i < 5; i++) assert(stateOf(i) == MTLCommandEncoderErrorStatePending);
    run->failPhase = 2; run->failIndex = 3; run->failBatchFirst = NSNotFound;       // record 3 failed, nothing was left open before it
    assert(stateOf(0) == MTLCommandEncoderErrorStateCompleted && stateOf(1) == MTLCommandEncoderErrorStateCompleted && stateOf(2) == MTLCommandEncoderErrorStateFaulted &&
           stateOf(3) == MTLCommandEncoderErrorStatePending && stateOf(4) == MTLCommandEncoderErrorStatePending);
    run->failBatchFirst = 2;                                                        // record 2 sat in the render submission that was still open
    assert(stateOf(0) == MTLCommandEncoderErrorStateCompleted && stateOf(1) == MTLCommandEncoderErrorStateAffected && stateOf(2) == MTLCommandEncoderErrorStateFaulted);
    run->failPhase = 3; run->tailFirst = 3;                                         // every record ran; the submission from record 3 on was not confirmed
    assert(stateOf(0) == MTLCommandEncoderErrorStateCompleted && stateOf(1) == MTLCommandEncoderErrorStateCompleted && stateOf(2) == MTLCommandEncoderErrorStateAffected &&
           stateOf(3) == MTLCommandEncoderErrorStateAffected && stateOf(4) == MTLCommandEncoderErrorStateAffected);
    run->tailFirst = NSNotFound;                                                    // everything was confirmed: a later failure undoes no encoder
    for (NSUInteger i = 0; i < 5; i++) assert(stateOf(i) == MTLCommandEncoderErrorStateCompleted);

    // without the option: the same failure, no infos, no key
    RedNaviMTLCommandBuffer *plain = (id)[(id<MTLCommandQueue>)queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [plain computeCommandEncoder];
    e.label = @"unused";
    [e insertDebugSignpost:@"ignored"];
    [e dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [e endEncoding];
    assert(plain.status == MTLCommandBufferStatusError && plain.error && !plain.error.userInfo[MTLCommandBufferEncoderInfoErrorKey] && !plain->encoderInfos && plain.errorOptions == MTLCommandBufferErrorOptionNone);
}

static void test_whole_level_copies(void) {
    NSUInteger (^records)(RedNaviMTLCommandBuffer *) = ^NSUInteger(RedNaviMTLCommandBuffer *cb) { return cb->records.count; };
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    id<MTLBlitCommandEncoder> e = (id)[cb blitCommandEncoder];
    // the source mip 1 (4x4) is the destination's first mip: levels min(4-1, 3-0) = 3, slices min(4, 2) = 2
    [e copyFromTexture:(id)rn_test_mip_texture(8, 8, 4, 4, MTLPixelFormatBGRA8Unorm, 1) toTexture:(id)rn_test_mip_texture(4, 4, 3, 2, MTLPixelFormatBGRA8Unorm, 1)];
    assert(records(cb) == 6 && cb.status != MTLCommandBufferStatusError);
    RNBlit *first = cb->records[0];
    assert(first->sourceLevel == 1 && first->destLevel == 0 && first->sz.width == 4);
    // the other direction: the destination's mip 1 matches the source's first mip
    cb = rn_test_command_buffer();
    e = (id)[cb blitCommandEncoder];
    [e copyFromTexture:(id)rn_test_mip_texture(4, 4, 3, 1, MTLPixelFormatBGRA8Unorm, 1) toTexture:(id)rn_test_mip_texture(8, 8, 4, 1, MTLPixelFormatBGRA8Unorm, 1)];
    first = cb->records[0];
    assert(records(cb) == 3 && first->sourceLevel == 0 && first->destLevel == 1);
    // sRGB <-> linear pairs of the same pixel format are valid Metal whole-level copies.
    cb = rn_test_command_buffer();
    e = (id)[cb blitCommandEncoder];
    [e copyFromTexture:(id)rn_test_mip_texture(8, 8, 2, 1, MTLPixelFormatBGRA8Unorm, 1) sourceSlice:0 sourceLevel:0
             toTexture:(id)rn_test_mip_texture(8, 8, 2, 1, MTLPixelFormatBGRA8Unorm_sRGB, 1) destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:2];
    assert(records(cb) == 2 && cb.status != MTLCommandBufferStatusError);
    // refusals append nothing: no mip of the right size, another pixel format, another sample count, a range outside a texture, differing mips
    void (^refused)(void (^)(id<MTLBlitCommandEncoder>)) = ^(void (^body)(id<MTLBlitCommandEncoder>)) {
        RedNaviMTLCommandBuffer *c = rn_test_command_buffer();
        body((id)[c blitCommandEncoder]);
        assert(records(c) == 0 && c.status == MTLCommandBufferStatusError);
    };
    refused(^(id<MTLBlitCommandEncoder> b) { [b copyFromTexture:(id)rn_test_mip_texture(8, 8, 1, 1, MTLPixelFormatBGRA8Unorm, 1) toTexture:(id)rn_test_mip_texture(5, 5, 1, 1, MTLPixelFormatBGRA8Unorm, 1)]; });
    refused(^(id<MTLBlitCommandEncoder> b) { [b copyFromTexture:(id)rn_test_mip_texture(8, 8, 1, 1, MTLPixelFormatBGRA8Unorm, 1) toTexture:(id)rn_test_mip_texture(8, 8, 1, 1, MTLPixelFormatRGBA8Unorm, 1)]; });
    refused(^(id<MTLBlitCommandEncoder> b) { [b copyFromTexture:(id)rn_test_mip_texture(8, 8, 1, 1, MTLPixelFormatBGRA8Unorm, 1) toTexture:(id)rn_test_mip_texture(8, 8, 1, 1, MTLPixelFormatBGRA8Unorm, 4)]; });
    refused(^(id<MTLBlitCommandEncoder> b) {
        [b copyFromTexture:(id)rn_test_mip_texture(8, 8, 3, 1, MTLPixelFormatBGRA8Unorm, 1) sourceSlice:0 sourceLevel:0 toTexture:(id)rn_test_mip_texture(8, 8, 3, 1, MTLPixelFormatBGRA8Unorm, 1)
          destinationSlice:0 destinationLevel:1 sliceCount:1 levelCount:3]; });                                   // destination levels run out; nothing from the first levels is appended
    refused(^(id<MTLBlitCommandEncoder> b) {
        [b copyFromTexture:(id)rn_test_mip_texture(8, 8, 3, 1, MTLPixelFormatBGRA8Unorm, 1) sourceSlice:0 sourceLevel:0 toTexture:(id)rn_test_mip_texture(8, 8, 3, 1, MTLPixelFormatBGRA8Unorm, 1)
          destinationSlice:0 destinationLevel:1 sliceCount:1 levelCount:2]; });                                   // mip 0 (8x8) against mip 1 (4x4)
    refused(^(id<MTLBlitCommandEncoder> b) {
        [b copyFromTexture:(id)rn_test_mip_texture(8, 8, 3, 1, MTLPixelFormatBGRA8Unorm, 1) sourceSlice:0 sourceLevel:0 toTexture:(id)rn_test_mip_texture(8, 8, 3, 1, MTLPixelFormatBGRA8Unorm, 1)
          destinationSlice:NSUIntegerMax destinationLevel:0 sliceCount:1 levelCount:1]; });                         // a wrapping slice index
}

static void test_slot_ranges(void) {
    const unsigned kind[3] = {RN_VK_BUFFER, RN_VK_UNIFORM_TEXEL_BUFFER, RN_VK_SAMPLER};
    unsigned mi[3] = {30, RN_MTL_MAX_TEXTURES - 46, 0}, counts[3] = {2, 46, 16};
    assert(!rn_slot_ranges(3, kind, mi, counts));                          // 64 elements, every span ends exactly at its limit
    counts[2] = 17;
    assert(rn_slot_ranges(3, kind, mi, counts) != nil);                    // 65 elements, and 17 samplers
    counts[2] = 16; counts[0] = 0;
    assert(rn_slot_ranges(3, kind, mi, counts) != nil);                    // zero count
    counts[0] = 2; mi[0] = 31;
    assert(rn_slot_ranges(3, kind, mi, counts) != nil);                    // buffers 31..32
    mi[0] = 30; mi[1] = RN_MTL_MAX_TEXTURES - 45;
    assert(rn_slot_ranges(3, kind, mi, counts) != nil);                    // textures exceed RN_MTL_MAX_TEXTURES
    mi[1] = RN_MTL_MAX_TEXTURES - 46; mi[2] = 1;
    assert(rn_slot_ranges(3, kind, mi, counts) != nil);                    // samplers 1..16
    mi[2] = 0; mi[0] = UINT_MAX;
    assert(rn_slot_ranges(3, kind, mi, counts) != nil);
    mi[0] = 30;
    assert(rn_slot_ranges(RN_VK_MAX_BINDINGS + 1, kind, mi, counts) != nil);
    const unsigned oneKind[1] = {RN_VK_STORAGE_MIP_CHAIN};
    unsigned oneMi[1] = {RN_MTL_MAX_TEXTURES - 1}, oneCount[1] = {8};
    assert(!rn_slot_ranges(1, oneKind, oneMi, oneCount));                  // a mip chain takes one slot, not its level count
    oneMi[0] = RN_MTL_MAX_TEXTURES;
    assert(rn_slot_ranges(1, oneKind, oneMi, oneCount) != nil);
    const unsigned freeKinds[4] = {RN_VK_STATIC_SAMPLER, RN_AIR_NULL_TEXTURE | (1u << 8), RN_AIR_COLOR_INPUT, RN_MTL_STAGE_CONSTANTS};
    const unsigned freeMi[4] = {99, 99, 99, 99}, freeCounts[4] = {1, 1, 1, 1};
    assert(!rn_slot_ranges(4, freeKinds, freeMi, freeCounts));             // these take no encoder slots
    const unsigned badKind[1] = {77};
    assert(rn_slot_ranges(1, badKind, oneMi, oneCount) != nil);
}

static RedNaviMTLTexture *rn_test_texel_texture(RedNaviMTLBuffer *backing) {
    RedNaviMTLTexture *t = [RedNaviMTLTexture new];
    t->isTexBuffer = YES; t->srcBuf = backing;
    return t;
}

static void test_texel_backing_in_no_copy_set(void) {
    RedNaviMTLBuffer *dispatchBuf = [RedNaviMTLBuffer new], *drawBuf = [RedNaviMTLBuffer new], *blitSrc = [RedNaviMTLBuffer new], *blitDst = [RedNaviMTLBuffer new];
    RedNaviMTLBuffer *beyondEvent = [RedNaviMTLBuffer new], *plain = [RedNaviMTLBuffer new];
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();

    RNDispatch *dp = [RNDispatch new];
    dp->texs[63] = rn_test_texel_texture(dispatchBuf);
    [cb->records addObject:dp];

    RNRenderPass *pass = [RNRenderPass new];
    RedNaviMTLBuffer *visibility = [RedNaviMTLBuffer new];
    pass->visibilityBuffer = visibility;
    RNDraw *draw = rn_pass_append_draw(pass);
    memset(draw, 0, sizeof(*draw));
    RedNaviMTLTexture *drawTex = rn_test_texel_texture(drawBuf);
    rn_pass_retain(pass, drawTex);
    draw->texs[1][62] = drawTex;
    RedNaviMTLTexture *clientBacked = [RedNaviMTLTexture new];     // backed by a buffer but not a texture buffer: not part of this set
    clientBacked->srcBuf = plain;
    rn_pass_retain(pass, clientBacked);
    draw->texs[0][5] = clientBacked;
    [cb->records addObject:pass];

    RNBlit *blit = [RNBlit new];
    blit->st = rn_test_texel_texture(blitSrc);
    blit->dt = rn_test_texel_texture(blitDst);
    [cb->records addObject:blit];

    [cb->records addObject:[RNEventOp new]];
    RNDispatch *late = [RNDispatch new];
    late->texs[40] = rn_test_texel_texture(beyondEvent);
    [cb->records addObject:late];

    NSSet *used = [cb noCopyBuffersUsedFrom:0];
    assert(used.count == 5 && [used containsObject:visibility]);
    assert([used containsObject:dispatchBuf] && [used containsObject:drawBuf] && [used containsObject:blitSrc] && [used containsObject:blitDst]);
    assert(![used containsObject:beyondEvent] && ![used containsObject:plain]);
    assert(![[cb noCopyBuffersUsedFrom:1] containsObject:dispatchBuf] && [[cb noCopyBuffersUsedFrom:1] containsObject:drawBuf]);
}

static NSData *rn_test_metallib(NSString *prefix, unsigned functions, uint64_t bitcodeOffset, uint32_t countField) {
    NSMutableData *entries = [NSMutableData data];
    for (unsigned i = 0; i < functions; i++) {
        NSString *name = [prefix stringByAppendingFormat:@"%05u", i];
        const unsigned nameLen = (unsigned)[name lengthOfBytesUsingEncoding:NSUTF8StringEncoding] + 1;
        const uint32_t size = 4 + (6 + nameLen) + 7 + 30 + 14 + 4;
        NSMutableData *e = [NSMutableData data];
        [e appendBytes:&size length:4];
        const uint16_t l16 = (uint16_t)nameLen, l1 = 1, l24 = 24, l8 = 8;
        [e appendBytes:"NAME" length:4]; [e appendBytes:&l16 length:2]; [e appendBytes:name.UTF8String length:nameLen];
        const uint8_t type = (uint8_t)(i % 3);
        [e appendBytes:"TYPE" length:4]; [e appendBytes:&l1 length:2]; [e appendBytes:&type length:1];
        const uint64_t offt[3] = {0, 0, bitcodeOffset};
        [e appendBytes:"OFFT" length:4]; [e appendBytes:&l24 length:2]; [e appendBytes:offt length:24];
        const uint64_t mdsz = 4;
        [e appendBytes:"MDSZ" length:4]; [e appendBytes:&l8 length:2]; [e appendBytes:&mdsz length:8];
        [e appendBytes:"ENDT" length:4];
        assert(e.length == size);
        [entries appendData:e];
    }
    NSMutableData *lib = [NSMutableData dataWithLength:0x58];
    uint8_t *h = lib.mutableBytes;
    memcpy(h, "MTLB", 4);
    const uint64_t flOff = 0x58, flSize = entries.length, bcOff = 0x58 + 4 + entries.length, bcSize = 4;
    memcpy(h + 0x18, &flOff, 8); memcpy(h + 0x20, &flSize, 8); memcpy(h + 0x48, &bcOff, 8); memcpy(h + 0x50, &bcSize, 8);
    [lib appendBytes:&countField length:4];
    [lib appendData:entries];
    [lib appendBytes:"BC\xC0\xDE" length:4];
    return lib;
}

static void test_metal_function_metadata(void) {
    NSMutableData *library = [rn_test_metallib(@"fixture_", 1, 0, 1) mutableCopy];
    const uint8_t publicBlock[] = {
        47, 0, 0, 0,
        'C', 'N', 'S', 'T', 11, 0, 1, 0, 'e', 'n', 'a', 'b', 0, MTLDataTypeBool, 7, 0, 1,
        'V', 'A', 'T', 'T', 7, 0, 1, 0, 'x', 'y', 0, 2, 0x80,
        'V', 'A', 'T', 'Y', 3, 0, 1, 0, MTLDataTypeFloat2,
        'E', 'N', 'D', 'T',
    };
    assert(sizeof(publicBlock) == publicBlock[0]);
    const uint64_t start = library.length, bytes = sizeof(publicBlock);
    memcpy((uint8_t *)library.mutableBytes + 0x28, &start, sizeof(start));
    memcpy((uint8_t *)library.mutableBytes + 0x30, &bytes, sizeof(bytes));
    [library appendBytes:publicBlock length:sizeof(publicBlock)];
    RedNaviMTLLibrary *lib = [[RedNaviMTLLibrary alloc] initWithDevice:nil data:library error:NULL];
    id<MTLFunction> function = [lib newFunctionWithName:@"fixture_00000"];
    MTLFunctionConstant *constant = function.functionConstantsDictionary[@"enab"];
    assert(constant && constant.index == 7 && constant.type == MTLDataTypeBool && constant.required);
    MTLVertexAttribute *attribute = function.vertexAttributes.firstObject;
    MTLAttribute *input = function.stageInputAttributes.firstObject;
    assert([attribute.name isEqualToString:@"xy"] && attribute.attributeType == MTLDataTypeFloat2 &&
           attribute.attributeIndex == 2 && attribute.active);
    assert([input.name isEqualToString:@"xy"] && input.attributeType == MTLDataTypeFloat2 && input.active);
    function = [lib newFunctionWithName:@"fixture_00000" constantValues:nil error:NULL];
    assert(function.functionConstantsDictionary[@"enab"] == constant);

    // A malformed metadata tag must never cause a read beyond its block or
    // make the AIR entry unusable.
    ((uint8_t *)library.mutableBytes)[start + 8] = 255;
    lib = [[RedNaviMTLLibrary alloc] initWithDevice:nil data:library error:NULL];
    function = [lib newFunctionWithName:@"fixture_00000"];
    assert(function && !function.functionConstantsDictionary.count && !function.vertexAttributes);
}

static void test_metallib_without_caps(void) {
    NSError *error = nil;
    NSData *big = rn_test_metallib(@"fn_", 8193, 0, 8193);
    RedNaviMTLLibrary *lib = [[RedNaviMTLLibrary alloc] initWithDevice:nil data:big error:&error];
    assert(lib && !error && lib.functionNames.count == 8193);
    assert([lib.functionNames.lastObject isEqualToString:@"fn_08192"]);
    RedNaviMTLFunction *last = (RedNaviMTLFunction *)[lib newFunctionWithName:@"fn_08192"];
    assert(last && [last->name isEqualToString:@"fn_08192"] && last->bitcode.length == 4);
    assert(memcmp(last->bitcode.bytes, "BC\xC0\xDE", 4) == 0 && last->type == MTLFunctionTypeVertex + (8192 % 3));

    unsigned count = 0;
    assert(rn_metallib_parse(big.bytes, big.length, NULL, 0, &count) == 0 && count == 8193);

    error = nil;
    assert(![[RedNaviMTLLibrary alloc] initWithDevice:nil data:rn_test_metallib(@"fn_", 3, 0, 4) error:&error] && error);
    error = nil;
    assert(![[RedNaviMTLLibrary alloc] initWithDevice:nil data:[big subdataWithRange:NSMakeRange(0, 0x58 + 4 + 40)] error:&error] && error);
    error = nil;
    assert(![[RedNaviMTLLibrary alloc] initWithDevice:nil data:rn_test_metallib(@"fn_", 2, 2, 2) error:&error] && error);   // the bitcode span leaves the declared section
    NSData *tiny = rn_test_metallib(@"fn_", 1, 0, 1);
    assert(rn_metallib_parse(tiny.bytes, tiny.length, NULL, 0, &count) == 0 && count == 1);
}

// External Metal functions expose a name, a stage and their compiler payload.
@interface RNHostFunctionCarrier : NSObject
@property(copy) NSString *name;
@property MTLFunctionType functionType;
@property(copy) NSData *bitcodeData;
@end
@implementation RNHostFunctionCarrier
@end

static void test_pipeline_link_refusal(void) {
    RedNaviMTLFunction *function = [RedNaviMTLFunction new];
    MTLLinkedFunctions *links = [MTLLinkedFunctions linkedFunctions];
    assert(!rn_has_link_requests(links));
    links.privateFunctions = @[(id)function];

    MTLComputePipelineDescriptor *compute = [MTLComputePipelineDescriptor new];
    RedNaviMTLFunction *kernel = [RedNaviMTLFunction new];
    kernel->name = @"k";
    kernel->type = MTLFunctionTypeKernel;
    compute.computeFunction = (id)kernel;

    // Non-visible or empty AIR definitions in binaryFunctions, groups, privateFunctions, or render linkedFunctions
    // must be rejected cleanly with an MTLLibraryErrorDomain error and no live pipeline.
    MTLLinkedFunctions *computeInvalid = [MTLLinkedFunctions linkedFunctions];
    computeInvalid.binaryFunctions = @[(id)function];
    compute.linkedFunctions = computeInvalid;
    NSError *error = nil;
    assert(!rn_pso_from_compute_descriptor(nil, compute, NULL, &error));
    assert([error.domain isEqual:MTLLibraryErrorDomain]);
    computeInvalid.binaryFunctions = nil;
    computeInvalid.groups = @{@"g": @[(id)function]};
    error = nil;
    assert(!rn_pso_from_compute_descriptor(nil, compute, NULL, &error));
    assert([error.domain isEqual:MTLLibraryErrorDomain]);
    compute.linkedFunctions = links;
    error = nil;
    RedNaviMTLComputePipelineState *invalidLink = rn_pso_from_compute_descriptor(nil, compute, NULL, &error);
    assert((!invalidLink || !invalidLink->c) && error);
    compute.linkedFunctions = nil;
    compute.supportAddingBinaryFunctions = YES;
    error = nil;
    RedNaviMTLComputePipelineState *addBin = rn_pso_from_compute_descriptor(nil, compute, NULL, &error);
    assert((!addBin || !addBin->c) && error);

    MTLRenderPipelineDescriptor *render = [MTLRenderPipelineDescriptor new];
    render.fragmentLinkedFunctions = links;
    error = nil;
    assert(!rn_render_pso_from_descriptor(nil, render, NULL, &error));
    assert([error.domain isEqual:MTLLibraryErrorDomain]);
    render.fragmentLinkedFunctions = [MTLLinkedFunctions linkedFunctions];
    render.supportAddingVertexBinaryFunctions = YES;
    error = nil;
    RedNaviMTLRenderPipelineState *addVertBin = rn_render_pso_from_descriptor(nil, render, NULL, &error);
    assert((!addVertBin || addVertBin->dead) && error);
}

static void test_embedded_function_lookup(void) {
    RNHostFunctionCarrier *carrier = [RNHostFunctionCarrier new];
    carrier.name = @"fn_00000";
    carrier.functionType = MTLFunctionTypeVertex;
    carrier.bitcodeData = rn_test_metallib(@"fn_", 1, 0, 1);
    NSData *air = [NSData dataWithBytes:"BC\xC0\xDE" length:4];
    RedNaviMTLFunction *vertex = rn_ensure_function(nil, carrier);
    assert(vertex && [vertex->name isEqual:carrier.name] && vertex->type == carrier.functionType);
    assert([vertex->bitcode isEqual:air]);

    carrier.name = @"missing";
    assert(!rn_ensure_function(nil, carrier));
    carrier.name = nil;
    assert(!rn_ensure_function(nil, carrier));
    carrier.name = @"fn_00000";
    carrier.functionType = MTLFunctionTypeFragment;
    assert(!rn_ensure_function(nil, carrier));

    MTLRenderPipelineDescriptor *render = [MTLRenderPipelineDescriptor new];
    render.vertexFunction = (id)vertex;
    render.fragmentFunction = (id)carrier;
    NSError *error = nil;
    assert(!rn_render_pso_from_descriptor(nil, render, NULL, &error));
    assert([error.domain isEqual:MTLLibraryErrorDomain] && error.code == MTLLibraryErrorFunctionNotFound);

    carrier.bitcodeData = rn_test_metallib(@"fn_", 3, 0, 3);
    carrier.name = @"fn_00001";
    RedNaviMTLFunction *fragment = rn_ensure_function(nil, carrier);
    assert(fragment && [fragment->name isEqual:carrier.name] && fragment->type == MTLFunctionTypeFragment);
    carrier.name = @"absent";
    assert(!rn_ensure_function(nil, carrier));

    carrier.functionType = MTLFunctionTypeKernel;
    carrier.bitcodeData = [NSData dataWithBytes:"MTLB" length:4];
    assert(!rn_ensure_function(nil, carrier));
    error = nil;
    assert(!rn_pso_from_function(nil, carrier, NULL, &error));
    assert([error.domain isEqual:MTLLibraryErrorDomain] && error.code == MTLLibraryErrorFunctionNotFound);

    // Two entries share the entire prefix that the old 128-byte parser buffer could hold.
    NSString *prefix = [@"x" stringByPaddingToLength:127 withString:@"x" startingAtIndex:0];
    carrier.bitcodeData = rn_test_metallib(prefix, 2, 0, 2);
    carrier.functionType = MTLFunctionTypeFragment;
    carrier.name = [prefix stringByAppendingString:@"00001"];
    RedNaviMTLFunction *longName = rn_ensure_function(nil, carrier);
    assert(longName && [longName.name isEqual:carrier.name]);
    carrier.name = prefix;
    assert(!rn_ensure_function(nil, carrier));

    carrier.functionType = MTLFunctionTypeKernel;
    carrier.name = @"raw_kernel";
    carrier.bitcodeData = air;
    RedNaviMTLFunction *raw = rn_ensure_function(nil, carrier);
    assert(raw && [raw->bitcode isEqual:air] && [raw->name isEqual:carrier.name] && raw->type == carrier.functionType);
}

static void test_function_constant_storage(void) {
    NSMutableArray<NSDictionary *> *fcs = [NSMutableArray new];
    NSMutableArray<NSData *> *payloads = [NSMutableArray new];
    for (unsigned i = 0; i < 130; i++) {
        uint32_t v = i;
        NSData *data = [NSData dataWithBytes:&v length:4];
        [payloads addObject:data];
        [fcs addObject:i == 129 ? @{@"name": @"last", @"data": data} : @{@"index": @(i), @"data": data}];
    }
    NSData *storage = rn_fc_storage(fcs);
    assert(storage && storage.length == 130 * sizeof(rn_air_const));
    const rn_air_const *c = storage.bytes;
    assert(c[0].index == 0 && c[0].name == NULL && c[0].size == 4 && c[0].data == payloads[0].bytes);
    assert(c[128].index == 128 && c[128].data == payloads[128].bytes);
    assert(c[129].index == -1 && c[129].name && !strcmp(c[129].name, "last") && c[129].size == 4 && c[129].data == payloads[129].bytes);
    NSData *empty = rn_fc_storage(@[]);
    assert(empty && empty.length == 0);
    assert(rn_fc_storage(nil).length == 0);
}

static RedNaviMTLCommandBuffer *rn_test_command_buffer(void) {
    return [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:nil executionQueue:nil handlers:nil];
}

static MTLRenderPassDescriptor *rn_test_attachmentless(NSUInteger w, NSUInteger h) {
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor new];
    d.renderTargetWidth = w;
    d.renderTargetHeight = h;
    return d;
}

static NSUInteger rn_test_pass_count(RedNaviMTLCommandBuffer *cb) {
    NSUInteger n = 0;
    for (id rec in cb->records) if ([rec isKindOfClass:[RNRenderPass class]]) n++;
    return n;
}

// CPU recording only. Check every snapshot after all rebinds and array growth.
static void bench_draw_recording(unsigned count, unsigned mode) {
    uint64_t times[RNBenchSamples];
    for (int sample = -RNBenchWarmup; sample < RNBenchSamples; sample++) @autoreleasepool {
        RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rn_test_attachmentless(32, 32)];
        [enc setRenderPipelineState:(id)[RedNaviMTLRenderPipelineState new]];
        RedNaviMTLBuffer *buf = [RedNaviMTLBuffer new];
        RedNaviMTLTexture *tex = [RedNaviMTLTexture new];
        if (mode) {
            [enc setVertexBuffer:(id)buf offset:0 atIndex:1];
            [enc setFragmentTexture:(id)tex atIndex:7];
        }
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < count; i++) {
            if (mode == 2) [enc setVertexBufferOffset:16u * i atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:i vertexCount:3];
        }
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        [enc endEncoding];
        RNRenderPass *pass = cb->records.lastObject;
        assert(pass && pass->drawCount == count);
        for (unsigned i = 0; i < count; i++) {
            const RNDraw *d = &pass->draws[i];
            assert(d->vertexStart == i && d->vertexCount == 3);
            if (mode) assert(d->bufs[0][1] == buf && d->texs[1][7] == tex && d->offs[0][1] == (mode == 2 ? 16u * i : 0));
        }
        if (sample >= 0) times[sample] = elapsed;
    }
    printf("record %u draws %s", count, mode == 2 ? "offset" : mode ? "bound" : "empty");
    bench_percentiles("pass_us", times, 1);
    puts("");
}

// Times only the parent's endEncoding; recording and checking stay outside the interval.
static void bench_parallel_merge(unsigned first, unsigned second) {
    enum { samples = 101 };
    uint64_t times[samples];
    for (int sample = -5; sample < samples; sample++) @autoreleasepool {
        RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
        id<MTLParallelRenderCommandEncoder> parent = [cb parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(32, 32)];
        RedNaviMTLRenderPipelineState *state = [RedNaviMTLRenderPipelineState new];
        for (unsigned i = 0; i < (second ? 2u : 1u); i++) {
            id<MTLRenderCommandEncoder> child = [parent renderCommandEncoder];
            [child setRenderPipelineState:(id)state];
            for (unsigned j = 0; j < (i ? second : first); j++)
                [child drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:(i ? first : 0) + j vertexCount:3];
            [child endEncoding];
        }
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [parent endEncoding];
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        RNRenderPass *pass = cb->records.lastObject;
        assert(pass && pass->drawCount == first + second);
        for (unsigned j = 0; j < pass->drawCount; j++) assert(pass->draws[j].vertexStart == j);
        if (sample >= 0) times[sample] = elapsed;
    }
    qsort_b(times, samples, sizeof(*times), ^int(const void *a, const void *b) {
        uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
        return (x > y) - (x < y);
    });
    printf("parallel merge %u+%u draws: p50 %.2f us, p95 %.2f us (%u samples, %zu bytes/draw)\n",
           first, second, times[50] / 1000.0, times[95] / 1000.0, samples, sizeof(RNDraw));
}

static void test_sparse_draw_copy(void) {
    RedNaviMTLBuffer *buf = [RedNaviMTLBuffer new];
    RedNaviMTLTexture *tex = [RedNaviMTLTexture new];
    RedNaviMTLSamplerState *sampler = [RedNaviMTLSamplerState new];
    RedNaviMTLAccelerationStructure *accel = [RedNaviMTLAccelerationStructure new];
    RNDraw src = {.hasMasks = YES, .vstrideMask = 1u << 31, .vstrides = {[31] = 24},
                  .vertexStart = 73, .barrierBefore = YES, .meshGroups = {1, 2, 3}};
    RNDraw dst;
    memset(&dst, 0xa5, sizeof(dst));
    for (unsigned s = 0; s < 2; s++) {
        src.bufMask[s] = 1u << 31; src.bufs[s][31] = buf; src.offs[s][31] = 64 + s;
        src.bytesMask[s] = 1u << 29; src.bytesPtr[s][29] = "xyz"; src.bytesLen[s][29] = 3;
        src.texMask[s] = RN_TM_BIT(127) | RN_TM_BIT(2); src.texs[s][127] = src.texs[s][2] = tex;
        src.accelMask[s] = 1u << 24; src.accels[s][24] = accel;
        src.sampMask[s] = 1u << 15; src.samps[s][15] = sampler;
        src.hasSampLod[s][15] = YES; src.sampLodMin[s][15] = 1; src.sampLodMax[s][15] = 7;
    }
    rn_copy_draw(&dst, &src);
    assert(dst.barrierBefore && dst.vertexStart == 73 && dst.meshGroups[2] == 3 && dst.vstrides[31] == 24);
    for (unsigned s = 0; s < 2; s++) {
        assert(dst.bufs[s][31] == buf && dst.offs[s][31] == 64 + s);
        assert(dst.bytesPtr[s][29] == src.bytesPtr[s][29] && dst.bytesLen[s][29] == 3);
        assert(dst.texs[s][127] == tex && dst.texs[s][2] == tex && dst.accels[s][24] == accel);
        assert(dst.samps[s][15] == sampler && dst.hasSampLod[s][15]);
        assert(dst.sampLodMin[s][15] == 1 && dst.sampLodMax[s][15] == 7);
    }
    src = (RNDraw){.hasMasks = YES};
    rn_copy_draw(&dst, &src);
    assert(!dst.bufMask[0] && !dst.texMask[1] && !dst.vstrideMask && !dst.barrierBefore);
    // Unused entries still contain the 0xa5 poison above. Even retaining one
    // as an Objective-C texture would crash before a batch could be opened.
    RNRenderPass *pass = [RNRenderPass new];
    *rn_pass_append_draw(pass) = dst;
    rn_prewarm_display_scan((rn_vk *)(void *)&dst, @[pass], 0);
    src.hasMasks = NO;
    src.texs[1][17] = tex;
    rn_copy_draw(&dst, &src);
    assert(dst.texs[1][17] == tex && (rn_draw_texture_mask(&dst, 1) & RN_TM_BIT(17)));
}

static void test_parallel_render_encoder(void) {
    test_sparse_draw_copy();
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    assert(![cb parallelRenderCommandEncoderWithDescriptor:[MTLRenderPassDescriptor new]]);
    assert(!cb->records.count);

    id<MTLParallelRenderCommandEncoder> parent = [cb parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(32, 32)];
    assert(parent);
    [[parent renderCommandEncoder] endEncoding];
    RedNaviMTLRenderCommandEncoder *a = (id)[parent renderCommandEncoder];
    RedNaviMTLRenderCommandEncoder *b = (id)[parent renderCommandEncoder];
    assert(a && b && a != b);
    RedNaviMTLRenderPipelineState *psoA = [RedNaviMTLRenderPipelineState new], *psoB = [RedNaviMTLRenderPipelineState new];

    dispatch_group_t group = dispatch_group_create();
    dispatch_semaphore_t bEnded = dispatch_semaphore_create(0);
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_group_async(group, queue, ^{
        [a setRenderPipelineState:(id<MTLRenderPipelineState>)psoA];
        [a setCullMode:MTLCullModeBack];
        [a drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:7 vertexCount:3];
        assert(!dispatch_semaphore_wait(bEnded, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        [a endEncoding];
    });
    dispatch_group_async(group, queue, ^{
        [b setRenderPipelineState:(id<MTLRenderPipelineState>)psoB];
        [b setCullMode:MTLCullModeFront];
        [b drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:11 vertexCount:6];
        [b endEncoding];
        dispatch_semaphore_signal(bEnded);
    });
    assert(!dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(rn_test_pass_count(cb) == 0 && cb.status != MTLCommandBufferStatusError);

    RNRenderPass *first = [a renderPass];
    RNDraw *original = first->draws;
    [parent endEncoding];
    [parent endEncoding];
    assert(cb.status != MTLCommandBufferStatusError && rn_test_pass_count(cb) == 1);
    RNRenderPass *merged = cb->records.lastObject;
    assert([merged isKindOfClass:[RNRenderPass class]] && merged->drawCount == 2);
    assert(merged->draws == original && !first->draws && first->drawCount == 0 && first->drawCap == 0);
    RNDraw *d0 = &merged->draws[0], *d1 = &merged->draws[1];
    assert(d0 != d1);
    assert(d0->pso == psoA && d0->vertexStart == 7 && d0->vertexCount == 3 && d0->cull == MTLCullModeBack);
    assert(d1->pso == psoB && d1->vertexStart == 11 && d1->vertexCount == 6 && d1->cull == MTLCullModeFront);
    assert(merged->attachmentlessW == 32 && merged->attachmentlessH == 32);
    assert([parent renderCommandEncoder] == nil);
    assert(rn_test_pass_count(cb) == 1);

    RedNaviMTLCommandBuffer *emptyCb = rn_test_command_buffer();
    id<MTLParallelRenderCommandEncoder> empty = [emptyCb parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(32, 32)];
    [empty endEncoding];
    [empty endEncoding];
    assert(rn_test_pass_count(emptyCb) == 1 && ((RNRenderPass *)emptyCb->records.lastObject)->drawCount == 0);

    RedNaviMTLCommandBuffer *openCb = rn_test_command_buffer();
    id<MTLParallelRenderCommandEncoder> open = [openCb parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(32, 32)];
    id<MTLRenderCommandEncoder> pending = [open renderCommandEncoder];
    assert(pending);
    [open endEncoding];
    assert(openCb.status == MTLCommandBufferStatusError && openCb.error);
    assert(rn_test_pass_count(openCb) == 0);
}

static void exercise_pass_retention(unsigned unique, unsigned rounds, BOOL report) {
    NSMutableString *resources[256];
    assert(unique > 0 && unique <= 256);
    // Equal values at distinct addresses must each stay alive for their draw.
    for (unsigned i = 0; i < unique; ++i) resources[i] = [NSMutableString stringWithString:@"resource"];
    RNRenderPass *pass = [RNRenderPass new];
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned r = 0; r < rounds; ++r)
        for (unsigned i = 0; i < unique; ++i) rn_pass_retain(pass, resources[i]);
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    assert(pass->retainedInlineCount + pass->retained.count == unique);
    for (unsigned i = 0; i < unique; ++i) {
        id kept = i < pass->retainedInlineCount ? (__bridge id)pass->retainedInline[i] : pass->retained[i - pass->retainedInlineCount];
        assert(kept == resources[i]);
    }
    if (report) printf("pass retain: %u resources, %.2f ns/binding\n", unique, (double)elapsed / unique / rounds);
}

static void test_flat_draw_slab_and_retained_resources(void) {
    // 1. Direct RNByteSlab allocation, alignment, >16 KiB overflow slab, and freeing.
    RNByteSlab *slabs = NULL;
    uint8_t smallSrc[128];
    memset(smallSrc, 0x3b, sizeof(smallSrc));
    void *pSmall = rn_slab_alloc(&slabs, smallSrc, sizeof(smallSrc), 16);
    assert(pSmall && ((uintptr_t)pSmall & 15u) == 0 && memcmp(pSmall, smallSrc, sizeof(smallSrc)) == 0);
    const size_t largeLen = slabs->cap + 2048;
    uint8_t *largeSrc = malloc(largeLen);
    assert(largeSrc);
    memset(largeSrc, 0x5d, largeLen);
    void *pLarge = rn_slab_alloc(&slabs, largeSrc, largeLen, 32);
    assert(pLarge && pLarge != pSmall && ((uintptr_t)pLarge & 31u) == 0 && memcmp(pLarge, largeSrc, largeLen) == 0);
    assert(slabs && slabs->next);
    rn_slab_free(slabs);

    // 2. Encoder records flat RNDraw structs, slab-backed inline bytes & multi-viewports, and retains objects after local ARC exit.
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rn_test_attachmentless(64, 64)];
    assert(enc);
    RedNaviMTLRenderPipelineState *pso = [RedNaviMTLRenderPipelineState new];
    __weak RedNaviMTLBuffer *weakBuf = nil;
    __weak RedNaviMTLSamplerState *weakSamp = nil;
    @autoreleasepool {
        RedNaviMTLBuffer *tmpBuf = [[RedNaviMTLBuffer alloc] init];
        RedNaviMTLSamplerState *tmpSamp = [RedNaviMTLSamplerState new];
        weakBuf = tmpBuf;
        weakSamp = tmpSamp;
        [enc setRenderPipelineState:(id<MTLRenderPipelineState>)pso];
        [enc setVertexBuffer:(id<MTLBuffer>)tmpBuf offset:64 atIndex:0];
        [enc setFragmentSamplerState:(id<MTLSamplerState>)tmpSamp atIndex:0];
        [enc setVertexBytes:smallSrc length:sizeof(smallSrc) atIndex:1];
        [enc setFragmentBytes:largeSrc length:largeLen atIndex:2];
        const MTLViewport vps[2] = {{0, 0, 32, 32, 0, 1}, {32, 0, 32, 64, 0, 1}};
        const MTLScissorRect scs[2] = {{0, 0, 32, 32}, {32, 0, 32, 64}};
        [enc setViewports:vps count:2];
        [enc setScissorRects:scs count:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
    }
    free(largeSrc);
    assert(weakBuf != nil && weakSamp != nil);
    assert(rn_test_pass_count(cb) == 1);
    RNRenderPass *rp = cb->records.lastObject;
    assert(rp->drawCount == 1 && rp->draws && rp->byteSlabs && (rp->retainedInlineCount + rp->retained.count) >= 3);
    const RNDraw *dr = &rp->draws[0];
    assert(dr->pso == pso && (dr->bytesMask[0] & (1u << 1)) && (dr->bytesMask[1] & (1u << 2)));
    assert(dr->bytesLen[0][1] == sizeof(smallSrc) && dr->bytesLen[1][2] == largeLen);
    assert(memcmp(dr->bytesPtr[0][1], smallSrc, sizeof(smallSrc)) == 0);
    assert(dr->nviewports == 2 && dr->extraViewports && dr->extraViewports[1][2] == 32.0);
    assert(dr->nscissors == 2 && dr->extraScissors && dr->extraScissors[1][0] == 32u);

    // 3. Parallel render encoder merges draws, byteSlabs, and retained resources when sub-encoders leave scope.
    RedNaviMTLCommandBuffer *pcb = rn_test_command_buffer();
    id<MTLParallelRenderCommandEncoder> parent = [pcb parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(64, 64)];
    __weak RedNaviMTLBuffer *weakParBuf = nil;
    @autoreleasepool {
        id<MTLRenderCommandEncoder> sub = [parent renderCommandEncoder];
        RedNaviMTLBuffer *parBuf = [[RedNaviMTLBuffer alloc] init];
        weakParBuf = parBuf;
        [sub setRenderPipelineState:(id<MTLRenderPipelineState>)pso];
        [sub setVertexBuffer:(id<MTLBuffer>)parBuf offset:0 atIndex:0];
        [sub setVertexBytes:smallSrc length:sizeof(smallSrc) atIndex:1];
        [sub drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [sub endEncoding];
    }
    assert(weakParBuf != nil);
    [parent endEncoding];
    assert(rn_test_pass_count(pcb) == 1);
    RNRenderPass *merged = pcb->records.lastObject;
    BOOL mergedKeptParBuf = [merged->retained containsObject:(id)weakParBuf];
    for (unsigned i = 0; !mergedKeptParBuf && i < merged->retainedInlineCount; i++)
        if ((__bridge id)merged->retainedInline[i] == (id)weakParBuf) mergedKeptParBuf = YES;
    assert(merged->drawCount == 1 && merged->byteSlabs != NULL && mergedKeptParBuf);
    assert(merged->draws[0].bytesLen[0][1] == sizeof(smallSrc));
}

static void test_parallel_fences(void) {
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    id<MTLParallelRenderCommandEncoder> parent = [cb parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(8, 8)];
    RedNaviMTLRenderCommandEncoder *a = (id)[parent renderCommandEncoder], *b = (id)[parent renderCommandEncoder];
    RedNaviMTLFence *f1 = [[RedNaviMTLFence alloc] initWithDevice:nil], *f2 = [[RedNaviMTLFence alloc] initWithDevice:nil];
    [b updateFence:(id<MTLFence>)f1 afterStages:MTLRenderStageFragment];
    [a waitForFence:(id<MTLFence>)f1 beforeStages:MTLRenderStageVertex];
    assert(!cb->records.count);
    [a endEncoding];
    [b endEncoding];
    [parent endEncoding];
    assert(cb.status == MTLCommandBufferStatusError && rn_test_pass_count(cb) == 0);

    RedNaviMTLCommandBuffer *ok = rn_test_command_buffer();
    parent = [ok parallelRenderCommandEncoderWithDescriptor:rn_test_attachmentless(8, 8)];
    a = (id)[parent renderCommandEncoder]; b = (id)[parent renderCommandEncoder];
    [b waitForFence:(id<MTLFence>)f1 beforeStages:MTLRenderStageVertex];
    [a updateFence:(id<MTLFence>)f2 afterStages:MTLRenderStageFragment];
    [b updateFence:(id<MTLFence>)[[RedNaviMTLFence alloc] initWithDevice:nil] afterStages:MTLRenderStageFragment];
    [b endEncoding];
    [a endEncoding];
    [parent endEncoding];
    assert(ok.status != MTLCommandBufferStatusError && ok->records.count == 4);
    assert([ok->records[0] isKindOfClass:[RNFenceOp class]] && ((RNFenceOp *)ok->records[0])->wait);
    assert([ok->records[1] isKindOfClass:[RNRenderPass class]]);
    assert(!((RNFenceOp *)ok->records[2])->wait && !((RNFenceOp *)ok->records[3])->wait);
}

@interface RNRecordingDrawable : NSObject <MTLDrawable> {
@public
    NSMutableArray *calls;
}
@end
@implementation RNRecordingDrawable
- (instancetype)init { if ((self = [super init])) calls = [NSMutableArray new]; return self; }
- (void)present { [calls addObject:@[@"present"]]; }
- (void)presentAtTime:(CFTimeInterval)t { [calls addObject:@[@"presentAtTime:", @(t)]]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)d { [calls addObject:@[@"presentAfterMinimumDuration:", @(d)]]; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)block {}
- (CFTimeInterval)presentedTime { return 0; }
- (NSUInteger)drawableID { return 0; }
@end

@interface RNLegacyDrawable : NSObject
@end
@implementation RNLegacyDrawable
- (void)present {}
@end

static void test_failed_drawable_release(void) {
    dispatch_queue_t worker = dispatch_queue_create("test.drawable.execute", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t handlers = dispatch_queue_create("test.drawable.handlers", DISPATCH_QUEUE_SERIAL);
    for (unsigned async = 0; async < 2; ++async) {
        RNHostCommand *cb = [[RNHostCommand alloc] initWithQueue:nil device:nil
            executionQueue:async ? worker : nil handlers:handlers];
        __weak RNRecordingDrawable *weakDrawable = nil;
        NSArray *calls;
        @autoreleasepool {
            RNRecordingDrawable *drawable = [RNRecordingDrawable new];
            weakDrawable = drawable;
            calls = drawable->calls;
            [cb presentDrawable:drawable];
            [cb presentDrawable:drawable atTime:1.5];
            [cb presentDrawable:drawable afterMinimumDuration:0.01];
        }
        @autoreleasepool { assert(weakDrawable && cb->presents.count == 3); }
        if (async) {
            cb->allowFrame = YES;
            cb->reject = YES;
        } else {
            [cb fail:@"encoding failed"];
        }
        __block BOOL releasedAtCompletion = NO;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
            assert(buffer.status == MTLCommandBufferStatusError);
            releasedAtCompletion = weakDrawable == nil;
        }];
        [cb commit];
        [cb waitUntilCompleted];
        // The client may keep the failed command buffer long after completion.
        assert(releasedAtCompletion && !weakDrawable && !cb->presents && !calls.count);
        assert([cb.error.localizedDescription isEqualToString:async ? @"mock rejected the submission" : @"encoding failed"]);
    }
    puts("Metal failed command buffers release unpresented drawables before callbacks: PASS");
}

static void test_queued_drawable_presents(void) {
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    RNRecordingDrawable *a = [RNRecordingDrawable new], *b = [RNRecordingDrawable new], *c = [RNRecordingDrawable new];
    [cb presentDrawable:a];
    [cb presentDrawable:b atTime:123.25];
    [cb presentDrawable:c afterMinimumDuration:0.25];
    [cb presentDrawable:nil];
    assert(cb->presents.count == 3 && !a->calls.count && !b->calls.count && !c->calls.count);
    [cb presentQueuedDrawables];
    assert([a->calls isEqual:@[@[@"present"]]]);
    assert(([b->calls isEqual:@[@[@"presentAtTime:", @123.25]]]));
    assert(([c->calls isEqual:@[@[@"presentAfterMinimumDuration:", @0.25]]]));
    [cb presentQueuedDrawables];
    assert(a->calls.count == 1 && b->calls.count == 1 && c->calls.count == 1);

    RedNaviMTLCommandBuffer *ordered = rn_test_command_buffer();
    RNRecordingDrawable *shared = [RNRecordingDrawable new];
    [ordered presentDrawable:shared atTime:1.5];
    [ordered presentDrawable:shared];
    [ordered presentDrawable:shared afterMinimumDuration:2.0];
    [ordered presentQueuedDrawables];
    assert([shared->calls isEqual:(@[@[@"presentAtTime:", @1.5], @[@"present"], @[@"presentAfterMinimumDuration:", @2.0]])]);

    RedNaviMTLCommandBuffer *failed = rn_test_command_buffer();
    RNRecordingDrawable *never = [RNRecordingDrawable new];
    [failed presentDrawable:never];
    [failed fail:@"test failure"];
    [failed fail:@"subsequent cleanup failure"];
    assert([failed.error.localizedDescription isEqualToString:@"test failure"]);
    [failed presentQueuedDrawables];
    assert(!never->calls.count);

    RedNaviMTLCommandBuffer *legacy = rn_test_command_buffer();
    RNLegacyDrawable *old = [RNLegacyDrawable new];
    [legacy presentDrawable:(id<MTLDrawable>)old afterMinimumDuration:0.5];
    assert(legacy.status == MTLCommandBufferStatusError && !legacy->presents.count);
}

@interface RNInlineOrderCommand : RedNaviMTLCommandBuffer {
@public
    dispatch_semaphore_t enteredRetire;
    dispatch_semaphore_t allowRetireFinish;
    BOOL observedAllowInline;
    BOOL didRunInline;
    BOOL addDummyTrailingSignal;
    pthread_t waiterThread;
}
@end

@implementation RNInlineOrderCommand
- (BOOL)commitBodyWithFrame:(RNFrameResources *)frame {
    assert(frame != nil && self->st == MTLCommandBufferStatusCommitted);
    if (addDummyTrailingSignal) {
        if (!frame->trailingSignals) frame->trailingSignals = [NSMutableArray new];
        [frame->trailingSignals addObject:[NSObject new]];
    }
    [self publishScheduled];
    [frameCondition lock];
    frame->batchSubmitted = YES;
    if (frameWaiters || synchronousWaiters) [frameCondition broadcast];
    [frameCondition unlock];
    void (^runRetire)(void) = ^{
        self->didRunInline = pthread_equal(pthread_self(), self->waiterThread) != 0;
        if (self->enteredRetire) dispatch_semaphore_signal(self->enteredRetire);
        if (self->allowRetireFinish) dispatch_semaphore_wait(self->allowRetireFinish, DISPATCH_TIME_FOREVER);
        [self publishCompletion];
        rn_frame_leave(frame);
    };
    [self scheduleDeferredRetirement:runRetire frame:frame];
    os_unfair_lock_lock(&self->stateLock);
    self->observedAllowInline = (self->retireThunk != nil);
    os_unfair_lock_unlock(&self->stateLock);
    return YES;
}
@end

static RNInlineOrderCommand *rn_make_inline_order_cmd(id<MTLCommandQueue> queue, dispatch_queue_t worker,
                                                      dispatch_queue_t handlers, RedNaviMTLTexture *tex) {
    RNInlineOrderCommand *cmd = [[RNInlineOrderCommand alloc] initWithQueue:queue device:nil executionQueue:worker handlers:handlers];
    RNRenderPass *rp = [RNRenderPass new];
    rp->nt = 1;
    rp->tex[0] = tex;
    rp->store[0] = YES;
    [cmd->records addObject:rp];
    return cmd;
}

// The mock publishes Scheduled before it installs and inspects retireThunk.
// Wait for the serial submit worker, not GPU completion, before reading that observation.
static void rn_submit_inline_order_cmd(RNInlineOrderCommand *cmd, dispatch_queue_t worker) {
    [cmd commit];
    [cmd waitUntilScheduled];
    dispatch_sync(worker, ^{});
}

static void test_inline_retire_ordering_and_handlers(void) {
    id<MTLCommandQueue> fakeQueue = (id<MTLCommandQueue>)[NSObject new];
    dispatch_queue_t worker = dispatch_queue_create("test.inline.exec", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t handlers = dispatch_queue_create("test.inline.handlers", DISPATCH_QUEUE_SERIAL);
    RedNaviMTLTexture *texs[4];
    for (int i = 0; i < 4; i++) {
        texs[i] = [RedNaviMTLTexture new];
        texs[i]->storageMode_ = MTLStorageModePrivate;
    }

    // 1. Callbacks, queued presents, and trailing signals must disable allowInlineRetire.
    {
        RNInlineOrderCommand *withCompleted = rn_make_inline_order_cmd(fakeQueue, worker, handlers, texs[0]);
        withCompleted->waiterThread = pthread_self();
        [withCompleted addCompletedHandler:^(id<MTLCommandBuffer> cb) { assert(cb.status == MTLCommandBufferStatusCompleted); }];
        rn_submit_inline_order_cmd(withCompleted, worker);
        [withCompleted waitUntilCompleted];
        assert(!withCompleted->observedAllowInline && !withCompleted->didRunInline);

        RNInlineOrderCommand *withScheduled = rn_make_inline_order_cmd(fakeQueue, worker, handlers, texs[0]);
        withScheduled->waiterThread = pthread_self();
        [withScheduled addScheduledHandler:^(id<MTLCommandBuffer> cb) { (void)cb; }];
        rn_submit_inline_order_cmd(withScheduled, worker);
        [withScheduled waitUntilCompleted];
        assert(!withScheduled->observedAllowInline && !withScheduled->didRunInline);

        RNInlineOrderCommand *withPresent = rn_make_inline_order_cmd(fakeQueue, worker, handlers, texs[0]);
        withPresent->waiterThread = pthread_self();
        [withPresent presentDrawable:[RNRecordingDrawable new]];
        rn_submit_inline_order_cmd(withPresent, worker);
        [withPresent waitUntilCompleted];
        assert(!withPresent->observedAllowInline && !withPresent->didRunInline);

        RNInlineOrderCommand *withSignal = rn_make_inline_order_cmd(fakeQueue, worker, handlers, texs[0]);
        withSignal->waiterThread = pthread_self();
        withSignal->addDummyTrailingSignal = YES;
        rn_submit_inline_order_cmd(withSignal, worker);
        [withSignal waitUntilCompleted];
        assert(!withSignal->observedAllowInline && !withSignal->didRunInline);
    }

    // 2. Deterministic cross-frame FIFO race: Frame 1 retires inline on a waiter thread while
    // Frame 2 (with a completedHandler) enters frameRetirement behind it. Frame 2 must wait
    // until Frame 1 publishes completion before running its retirement/completedHandler.
    {
        // Completion is published just before the previous frame leaves the ring.
        dispatch_sync(frameRetirement, ^{});
        dispatch_semaphore_t gate = dispatch_semaphore_create(0);
        dispatch_async(frameRetirement, ^{
            dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
        });

        RNInlineOrderCommand *cb1 = rn_make_inline_order_cmd(fakeQueue, worker, handlers, texs[0]);
        cb1->enteredRetire = dispatch_semaphore_create(0);
        cb1->allowRetireFinish = dispatch_semaphore_create(0);
        rn_submit_inline_order_cmd(cb1, worker);
        assert(cb1->observedAllowInline);

        dispatch_semaphore_t waiterDone = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            cb1->waiterThread = pthread_self();
            [cb1 waitUntilCompleted];
            dispatch_semaphore_signal(waiterDone);
        });
        assert(!dispatch_semaphore_wait(cb1->enteredRetire, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        assert(cb1->didRunInline && cb1.status == MTLCommandBufferStatusScheduled);

        RNInlineOrderCommand *cb2 = rn_make_inline_order_cmd(fakeQueue, worker, handlers, texs[1]);
        __block atomic_int cb2HandlerRan = 0;
        dispatch_semaphore_t cb2Done = dispatch_semaphore_create(0);
        [cb2 addCompletedHandler:^(id<MTLCommandBuffer> cb) {
            assert(cb1.status == MTLCommandBufferStatusCompleted);
            assert(cb.status == MTLCommandBufferStatusCompleted);
            atomic_store(&cb2HandlerRan, 1);
            dispatch_semaphore_signal(cb2Done);
        }];
        rn_submit_inline_order_cmd(cb2, worker);
        assert(!cb2->observedAllowInline);

        // Release frameRetirement gate; cb1's stub must block frameRetirement until cb1 completes.
        dispatch_semaphore_signal(gate);
        assert(dispatch_semaphore_wait(cb2Done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC)) != 0);
        assert(atomic_load(&cb2HandlerRan) == 0 && cb2.status != MTLCommandBufferStatusCompleted);

        // Allow cb1 inline retirement to complete; both cb1 and cb2 must now complete in FIFO order.
        dispatch_semaphore_signal(cb1->allowRetireFinish);
        assert(!dispatch_semaphore_wait(waiterDone, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        assert(!dispatch_semaphore_wait(cb2Done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        [cb2 waitUntilCompleted];
        assert(cb1.status == MTLCommandBufferStatusCompleted && cb2.status == MTLCommandBufferStatusCompleted);
    }

    // 3. Multi-frame concurrent ordering stress: race Frame 0 inline waitUntilCompleted against
    // concurrent submissions of Frames 1..3 with handlers on the same queue.
    for (int round = 0; round < 64; round++) {
        RNInlineOrderCommand *cbs[4];
        __block atomic_int completionOrder = 0;
        for (int i = 0; i < 4; i++) {
            cbs[i] = rn_make_inline_order_cmd(fakeQueue, worker, handlers, texs[i]);
            if (i > 0) {
                RNInlineOrderCommand *prev = cbs[i - 1];
                const int expectedIdx = i - 1;
                [cbs[i] addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                    assert(prev.status == MTLCommandBufferStatusCompleted);
                    assert(cb.status == MTLCommandBufferStatusCompleted);
                    assert(atomic_fetch_add(&completionOrder, 1) == expectedIdx);
                }];
            }
        }
        RNInlineOrderCommand *cb0 = cbs[0];
        [cb0 commit];
        dispatch_semaphore_t w0 = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            [cb0 waitUntilCompleted];
            dispatch_semaphore_signal(w0);
        });
        for (int i = 1; i < 4; i++) [cbs[i] commit];
        assert(!dispatch_semaphore_wait(w0, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        for (int i = 1; i < 4; i++) [cbs[i] waitUntilCompleted];
        assert(atomic_load(&completionOrder) == 3);
    }
}

// A colour input (set 3) must carry the InputAttachmentIndex the plug-in binds it as.
static size_t rn_test_input_spv(uint32_t *w, BOOL withIndex, uint32_t index) {
    size_t n = 0;
    w[n++] = 0x07230203u; w[n++] = 0x00010000u; w[n++] = 0; w[n++] = 20; w[n++] = 0;
    const uint32_t head[] = {(4u << 16) | 21u, 1u, 32u, 0u, (4u << 16) | 32u, 2u, 0u, 1u};   // %1 = OpTypeInt, %2 = OpTypePointer UniformConstant %1
    memcpy(w + n, head, sizeof(head)); n += sizeof(head) / 4;
    w[n++] = (4u << 16) | 71u; w[n++] = 10u; w[n++] = 34u; w[n++] = 3u;
    w[n++] = (4u << 16) | 71u; w[n++] = 10u; w[n++] = 33u; w[n++] = 5u;
    if (withIndex) { w[n++] = (4u << 16) | 71u; w[n++] = 10u; w[n++] = 43u; w[n++] = index; }
    w[n++] = (4u << 16) | 59u; w[n++] = 2u; w[n++] = 10u; w[n++] = 0u;
    return n * 4;
}

static void test_input_attachment_index(void) {
    uint32_t spv[64];
    rn_vk_binding input = {.binding = 5, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = 2};
    size_t bytes = rn_test_input_spv(spv, YES, 2);
    rn_air_descriptor d[2];
    assert(rn_air_spirv_descriptors(spv, bytes, d, 2) == 1 && d[0].set == 3 && d[0].binding == 5 && d[0].input_attachment_index == 2);
    assert(!rn_descriptors_ok(1, spv, bytes, &input, 1));
    input.input_attachment_index = 1;
    assert(rn_descriptors_ok(1, spv, bytes, &input, 1) != nil);                    // the module reads colour 2, the plug-in binds colour 1
    input.input_attachment_index = 2;
    bytes = rn_test_input_spv(spv, YES, 1);
    assert(rn_descriptors_ok(1, spv, bytes, &input, 1) != nil);
    bytes = rn_test_input_spv(spv, NO, 0);
    assert(rn_air_spirv_descriptors(spv, bytes, d, 2) == 1 && d[0].input_attachment_index == UINT32_MAX);
    assert(rn_descriptors_ok(1, spv, bytes, &input, 1) != nil);                    // no decoration: refused
    bytes = rn_test_input_spv(spv, YES, 2);
    assert(rn_descriptors_ok(0, spv, bytes, &input, 1) != nil);                    // a vertex stage has no colour inputs
}

static RedNaviMTLBuffer *rn_test_inline_buffer(id<MTLDevice> dev, void *memory, NSUInteger length, NSUInteger options) {
    RedNaviMTLBuffer *b = [RedNaviMTLBuffer new];
    b->dev = dev; b->len = length; b->userPtr = memory; b->options = options;
    return b;
}

static void test_inline_descriptor_encoder(void) {
    id<MTLDevice> dev = (id)[NSObject new], other = (id)[NSObject new];
    MTLArgumentDescriptor *(^descriptor)(MTLDataType, NSUInteger, NSUInteger) = ^(MTLDataType type, NSUInteger index, NSUInteger count) {
        MTLArgumentDescriptor *d = [MTLArgumentDescriptor argumentDescriptor];
        d.dataType = type; d.index = index; d.arrayLength = count;
        return d;
    };
    RNInlineArgumentEncoder *enc = rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeUInt, 5, 0), descriptor(MTLDataTypeFloat3, 20, 2), descriptor(MTLDataTypeHalf2x3, 9, 0)]);
    assert(enc && enc.encodedLength == 64 && enc.alignment == 16 && enc.device == dev);
    enc.label = @"inline"; assert([enc.label isEqualToString:@"inline"]);

    void *memory = NULL;
    assert(posix_memalign(&memory, 64, 192) == 0);
    memset(memory, 0x5A, 192);
    uint8_t *bytes = memory;
    RedNaviMTLBuffer *good = rn_test_inline_buffer(dev, memory, 192, 0);
    [enc setArgumentBuffer:(id)good startOffset:16 arrayElement:1];       // base 16 + 64
    uint8_t *p5 = [enc constantDataAtIndex:5], *p20 = [enc constantDataAtIndex:20], *p21 = [enc constantDataAtIndex:21], *p9 = [enc constantDataAtIndex:9];
    assert(p5 == bytes + 80 && p20 == bytes + 96 && p21 == bytes + 112 && p9 == bytes + 128);
    assert(![enc constantDataAtIndex:6] && ![enc constantDataAtIndex:22] && ![enc constantDataAtIndex:4]);
    const uint32_t v5 = 0xA5A5A5A5u; memcpy(p5, &v5, 4);
    memset(p20, 0x11, 16); memset(p21, 0x22, 16); memset(p9, 0x33, 16);
    for (int i = 0; i < 192; i++) {
        const uint8_t want = (i >= 80 && i < 84) ? 0xA5 : (i >= 96 && i < 112) ? 0x11 : (i >= 112 && i < 128) ? 0x22 : (i >= 128 && i < 144) ? 0x33 : 0x5A;
        assert(bytes[i] == want);
    }

    RedNaviMTLBuffer *foreign = rn_test_inline_buffer(other, memory, 192, 0);
    RedNaviMTLBuffer *priv = rn_test_inline_buffer(dev, memory, 192, MTLResourceStorageModePrivate);
    RedNaviMTLBuffer *none = rn_test_inline_buffer(dev, NULL, 192, 0);
    RedNaviMTLBuffer *aliasable = rn_test_inline_buffer(dev, memory, 192, 0);
    aliasable->aliasable = YES;
    void (^valid)(void) = ^{ [enc setArgumentBuffer:(id)good offset:0]; assert([enc constantDataAtIndex:5] == bytes); };
    valid(); [enc setArgumentBuffer:nil offset:0]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)foreign offset:0]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)priv offset:0]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)none offset:0]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)aliasable offset:0]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)good offset:8]; assert(![enc constantDataAtIndex:5]);            // misaligned
    valid(); [enc setArgumentBuffer:(id)good offset:144]; assert(![enc constantDataAtIndex:5]);           // 144 + 64 > 192
    valid(); [enc setArgumentBuffer:(id)good offset:NSUIntegerMax - 15]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)good startOffset:0 arrayElement:NSUIntegerMax]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)good startOffset:NSUIntegerMax - 15 arrayElement:1]; assert(![enc constantDataAtIndex:5]);
    valid(); [enc setArgumentBuffer:(id)good startOffset:0 arrayElement:3]; assert(![enc constantDataAtIndex:5]);   // element 3 needs 256 bytes
    valid(); [enc setArgumentBuffer:(id)good startOffset:0 arrayElement:2]; assert([enc constantDataAtIndex:5] == bytes + 128);
    bool raised = false;
    @try { [enc setTexture:nil atIndex:0]; } @catch (NSException *e) { raised = [e.name isEqualToString:NSInvalidArgumentException]; }
    assert(raised);

    // A later descriptor wins a shared ID; ids with gaps take no padding.
    RNInlineArgumentEncoder *dup = rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeUInt, 3, 0), descriptor(MTLDataTypeUShort, 3, 0), descriptor(MTLDataTypeUChar4, 100, 0)]);
    assert(dup && dup.encodedLength == 12 && dup.alignment == 4);
    [dup setArgumentBuffer:(id)good offset:0];
    assert([dup constantDataAtIndex:3] == bytes + 4 && [dup constantDataAtIndex:100] == bytes + 8 && ![dup constantDataAtIndex:4]);

    // Refusals: resources, an unknown type, a block alignment after the first descriptor, an index range that wraps, no descriptors.
    assert(!rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypePointer, 0, 0)]));
    assert(!rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeTexture, 0, 0)]));
    assert(!rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeSampler, 0, 0)]));
    assert(!rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeUInt, 0, 0), descriptor(MTLDataTypePointer, 1, 0)]));
    MTLArgumentDescriptor *aligned = descriptor(MTLDataTypeUInt, 1, 0);
    aligned.constantBlockAlignment = 16;
    assert(!rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeUInt, 0, 0), aligned]));
    RNInlineArgumentEncoder *first = rn_inline_descriptor_encoder(dev, @[aligned]);
    assert(first && first.alignment == 4 && first.encodedLength == 4);      // the layout's alignment is the type's natural one
    [first setArgumentBuffer:(id)good offset:4];
    assert([first constantDataAtIndex:1] == bytes + 4);
    assert(!rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeUInt, UINT32_MAX, 2)]));
    assert(!rn_inline_descriptor_encoder(dev, @[descriptor(MTLDataTypeUInt, (NSUInteger)UINT32_MAX + 1, 0)]));
    assert(!rn_inline_descriptor_encoder(dev, @[]));
    assert(!rn_inline_descriptor_encoder(dev, nil));

    // Reflected spans go through the same constructor.
    const rn_air_inline_span ok[2] = {{5, 1, 0, 4, 4}, {20, 2, 16, 4, 4}};
    RNInlineArgumentEncoder *reflected = [RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:ok count:2 reserved:0];
    assert(reflected && reflected.encodedLength == 32 && reflected.alignment == 16);
    [reflected setArgumentBuffer:(id)good offset:32];
    assert([reflected constantDataAtIndex:5] == bytes + 32 && [reflected constantDataAtIndex:21] == bytes + 52 && ![reflected constantDataAtIndex:6]);
    const rn_air_inline_span hugeStride[1] = {{0, 2, 0, UINT64_MAX, 4}};
    const rn_air_inline_span tooFar[1] = {{0, 2, 24, 8, 4}};
    const rn_air_inline_span wrapIds[1] = {{UINT32_MAX, 2, 0, 4, 4}};
    const rn_air_inline_span zeroSize[1] = {{0, 1, 0, 0, 0}};
    const rn_air_inline_span zeroCount[1] = {{0, 0, 0, 4, 4}};
    const rn_air_inline_span overlap[1] = {{0, 2, 0, 2, 4}};
    const rn_air_inline_span pastEnd[1] = {{0, 1, 30, 4, 4}};
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:hugeStride count:1 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:tooFar count:1 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:wrapIds count:1 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:zeroSize count:1 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:zeroCount count:1 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:overlap count:1 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:pastEnd count:1 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:ok count:0 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:16 spans:ok count:2 reserved:1]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:0 alignment:16 spans:ok count:2 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:32 alignment:0 spans:ok count:2 reserved:0]);
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:48 alignment:32 spans:ok count:2 reserved:0]);   // length not a multiple of the alignment
    assert(![RNInlineArgumentEncoder encoderWithDevice:dev length:24 alignment:12 spans:ok count:2 reserved:0]);   // alignment not a power of two
    free(memory);
}

static void test_counter_op_import_segment(void) {
    RedNaviMTLBuffer *dst = [RedNaviMTLBuffer new];
    RedNaviMTLTexture *texelBacked = rn_test_texel_texture(dst);
    RNCounterOp *sampleOp = [RNCounterOp new];
    sampleOp->kind = 0;
    sampleOp->index = 0;
    RNCounterOp *resolveOp = [RNCounterOp new];
    resolveOp->kind = 1;
    resolveOp->index = 0;
    resolveOp->count = 2;
    resolveOp->dst = dst;

    RNBlit *blit = [RNBlit new];
    blit->st = texelBacked;

    NSMutableOrderedSet *written = [NSMutableOrderedSet new];
    NSMutableSet *disallow = [NSMutableSet new];
    NSMutableSet *reads = [NSMutableSet new];
    assert(rn_import_segment_dma(@[sampleOp, blit, resolveOp], 0, written, NULL, disallow, reads, nil));

    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    [cb->records addObject:sampleOp];
    [cb->records addObject:resolveOp];
    NSSet *used = [cb noCopyBuffersUsedFrom:0];
    assert(used.count == 1 && [used containsObject:dst]);
}

static void test_shared_event_listeners(void) {
    RedNaviMTLSharedEvent *ev = [[RedNaviMTLSharedEvent alloc] initLocalWithDevice:nil];
    assert(ev);
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] init];
    [ev setSignaledValue:5];

    dispatch_semaphore_t sImmediate = dispatch_semaphore_create(0);
    __block uint64_t gotImmediate = 0;
    [ev notifyListener:listener atValue:3 block:^(id<MTLSharedEvent> e, uint64_t val) {
        (void)e;
        gotImmediate = val;
        dispatch_semaphore_signal(sImmediate);
    }];
    assert(!dispatch_semaphore_wait(sImmediate, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(gotImmediate >= 5);

    dispatch_semaphore_t s10 = dispatch_semaphore_create(0);
    dispatch_semaphore_t s20 = dispatch_semaphore_create(0);
    __block uint64_t got10 = 0, got20 = 0;
    [ev notifyListener:listener atValue:20 block:^(id<MTLSharedEvent> e, uint64_t val) {
        (void)e;
        got20 = val;
        dispatch_semaphore_signal(s20);
    }];
    [ev notifyListener:listener atValue:10 block:^(id<MTLSharedEvent> e, uint64_t val) {
        (void)e;
        got10 = val;
        dispatch_semaphore_signal(s10);
    }];
    assert(dispatch_semaphore_wait(s10, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC)) != 0);
    [ev signalValueAtLeast:12];
    assert(!dispatch_semaphore_wait(s10, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(got10 >= 12);
    assert(dispatch_semaphore_wait(s20, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC)) != 0);
    [ev setSignaledValue:25];
    assert(!dispatch_semaphore_wait(s20, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    assert(got20 >= 25);
}

static int signal_shared_event_from_child(const char *name) {
    @autoreleasepool {
        RedNaviMTLSharedEvent *peer = [[RedNaviMTLSharedEvent alloc] initWithDevice:nil shmName:@(name) create:NO];
        if (![peer waitUntilSignaledValue:1 timeoutMS:3000]) return 1;
        peer.signaledValue = 10;
        if (![peer waitUntilSignaledValue:11 timeoutMS:3000]) return 1;
        peer.signaledValue = 20;
        if (![peer waitUntilSignaledValue:21 timeoutMS:3000]) return 1;
        // An older plug-in updates the timeline word without sending a wake.
        atomic_store_explicit(&peer->state->value, 30, memory_order_release);
        if (![peer waitUntilSignaledValue:31 timeoutMS:3000]) return 1;
        peer.signaledValue = UINT64_MAX;
        return 0;
    }
}

static void test_cross_process_event_listeners(char *executable, char *const envp[]) {
    RedNaviMTLSharedEvent *event = [[RedNaviMTLSharedEvent alloc] initWithDevice:nil shmName:nil create:YES];
    RedNaviSharedEventHandle *handle = (RedNaviSharedEventHandle *)[event newSharedEventHandle];
    assert(handle->shmName);
    pid_t child;
    char *const args[] = {executable, "--signal-shared-event", (char *)handle->shmName.UTF8String, NULL};
    assert(posix_spawnp(&child, executable, NULL, NULL, args, envp) == 0);

    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] init];
    dispatch_semaphore_t at10 = dispatch_semaphore_create(0);
    dispatch_semaphore_t at20 = dispatch_semaphore_create(0);
    dispatch_semaphore_t at30 = dispatch_semaphore_create(0);
    dispatch_semaphore_t atMax = dispatch_semaphore_create(0);
    __weak RedNaviMTLSharedEvent *expectedEvent = event;
    [event notifyListener:listener atValue:20 block:^(id<MTLSharedEvent> observed, uint64_t value) {
        assert(observed == (id)expectedEvent && value == 20);
        dispatch_semaphore_signal(at20);
    }];
    [event notifyListener:listener atValue:UINT64_MAX block:^(id<MTLSharedEvent> observed, uint64_t value) {
        assert(observed == (id)expectedEvent && value == UINT64_MAX);
        dispatch_semaphore_signal(atMax);
    }];
    [event notifyListener:listener atValue:10 block:^(id<MTLSharedEvent> observed, uint64_t value) {
        assert(observed == (id)expectedEvent && value == 10);
        dispatch_semaphore_signal(at10);
    }];
    [event notifyListener:listener atValue:30 block:^(id<MTLSharedEvent> observed, uint64_t value) {
        assert(observed == (id)expectedEvent && value == 30);
        dispatch_semaphore_signal(at30);
    }];

    event.signaledValue = 1;
    assert(dispatch_semaphore_wait(at10, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    assert(dispatch_semaphore_wait(at20, DISPATCH_TIME_NOW) != 0);
    event.signaledValue = 11;
    assert(dispatch_semaphore_wait(at20, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    assert(dispatch_semaphore_wait(at30, DISPATCH_TIME_NOW) != 0);
    event.signaledValue = 21;
    assert(dispatch_semaphore_wait(at30, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    assert(dispatch_semaphore_wait(atMax, DISPATCH_TIME_NOW) != 0);
    event.signaledValue = 31;
    assert(dispatch_semaphore_wait(atMax, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) == 0);
    assert(event.signaledValue == UINT64_MAX);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    dispatch_sync(listener.dispatchQueue, ^{});
    assert(dispatch_semaphore_wait(at10, DISPATCH_TIME_NOW) != 0);
    assert(dispatch_semaphore_wait(at20, DISPATCH_TIME_NOW) != 0);
    assert(dispatch_semaphore_wait(at30, DISPATCH_TIME_NOW) != 0);
    assert(dispatch_semaphore_wait(atMax, DISPATCH_TIME_NOW) != 0);
}

static void test_sync_dependency_contract(void) {
    // CPU writes to a shared event are timeline signals, not assignments: a
    // smaller value is ignored locally and through the shared-memory object.
    RedNaviMTLSharedEvent *local = [[RedNaviMTLSharedEvent alloc] initLocalWithDevice:nil];
    assert(local);
    [local setSignaledValue:7];
    assert(local.signaledValue == 7);
    [local setSignaledValue:4];
    assert(local.signaledValue == 7);
    [local setSignaledValue:9];
    assert(local.signaledValue == 9);

    RedNaviMTLSharedEvent *first = [[RedNaviMTLSharedEvent alloc] initWithDevice:nil shmName:nil create:YES];
    assert(first && first->shmName);
    RedNaviMTLSharedEvent *second = [[RedNaviMTLSharedEvent alloc] initWithDevice:nil shmName:first->shmName create:NO];
    assert(second);
    [first setSignaledValue:33];
    assert([second waitFor:33 timeoutMS:1000] && second.signaledValue == 33);
    [second setSignaledValue:12];
    assert(first.signaledValue == 33 && second.signaledValue == 33);

    // Every fence update owns a completion ticket. Retiring the first producer
    // must not satisfy a wait encoded for a later update of the same fence.
    RedNaviMTLFence *fence = [[RedNaviMTLFence alloc] initWithDevice:nil];
    RNFenceTicket *firstUpdate = [fence ticketForWait:NO];
    RNFenceTicket *firstWait = [fence ticketForWait:YES];
    RNFenceTicket *secondUpdate = [fence ticketForWait:NO];
    RNFenceTicket *secondWait = [fence ticketForWait:YES];
    assert(firstUpdate && firstUpdate == firstWait);
    assert(secondUpdate && secondUpdate == secondWait && secondUpdate != firstUpdate);
    assert(![firstWait isSignaled] && ![secondWait isSignaled]);
    [firstUpdate signal];
    assert([firstWait isSignaled] && ![secondWait isSignaled]);
    [secondUpdate signal];
    assert([secondWait isSignaled]);

    RNFenceOp *update1 = rn_fence_op(nil, (id<MTLFence>)fence, NO);
    RNFenceOp *wait1 = rn_fence_op(nil, (id<MTLFence>)fence, YES);
    assert(update1 && wait1 && rn_gpu_dependency_matches(update1, wait1, nil));
    RNFenceOp *update2 = rn_fence_op(nil, (id<MTLFence>)fence, NO);
    assert(update2 && !rn_gpu_dependency_matches(update2, wait1, nil));
    assert(!rn_gpu_dependency_matches(wait1, update1, nil));

    // Event dependencies are timeline comparisons on one device-local event.
    RedNaviMTLSharedEvent *depEvent = [[RedNaviMTLSharedEvent alloc] initLocalWithDevice:nil];
    RNEventOp *signal6 = [RNEventOp new], *wait5 = [RNEventOp new], *wait7 = [RNEventOp new];
    signal6->event = depEvent; signal6->value = 6; signal6->wait = NO;
    wait5->event = depEvent; wait5->value = 5; wait5->wait = YES;
    wait7->event = depEvent; wait7->value = 7; wait7->wait = YES;
    assert(rn_gpu_dependency_matches(signal6, wait5, nil));
    assert(!rn_gpu_dependency_matches(signal6, wait7, nil));
    assert(!rn_gpu_dependency_matches(wait5, signal6, nil));
    depEvent->deviceOnly = NO;
    assert(!rn_gpu_dependency_matches(signal6, wait5, nil));

    // A consumer whose accepted producer failed cannot report successful
    // dependency completion. This is the host half of the partial-failure rule.
    RNFrameResources *producer = [RNFrameResources new], *consumer = [RNFrameResources new];
    consumer->gpuPredecessors = [NSMutableSet setWithObject:producer];
    assert(!rn_frame_dependency_failed(consumer));
    atomic_store(&producer->gpuFailed, true);
    assert(rn_frame_dependency_failed(consumer));
}

static void test_frame_hazard_matrix(void) {
    enum { READ = 1, WRITE = 2 };
    const struct { unsigned a, b; BOOL same, expect; } cases[] = {
        {READ, READ, YES, YES},
        {WRITE, READ, YES, NO},
        {READ, WRITE, YES, NO},
        {WRITE, WRITE, YES, NO},
        {WRITE, WRITE, NO, YES},
        {READ, READ, NO, YES},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        RNFrameResources *pending = [RNFrameResources new], *next = [RNFrameResources new];
        id resourceA = @(0x7100 + i);
        id resourceB = cases[i].same ? resourceA : @(0x7200 + i);
        [(cases[i].a & WRITE ? pending->writes : pending->reads) addObject:resourceA];
        [(cases[i].b & WRITE ? next->writes : next->reads) addObject:resourceB];
        rn_frame_enter(pending);
        assert(rn_frame_available(next) == cases[i].expect);
        rn_frame_leave(pending);
    }

    RNFrameResources *stagingProducer = [RNFrameResources new], *reader = [RNFrameResources new];
    id staged = @(0x7300);
    [reader->reads addObject:staged];
    rn_frame_enter(stagingProducer);
    rn_frame_publish_staging_uploads(stagingProducer, [NSMutableSet setWithObject:staged]);
    assert(!rn_frame_available(reader));
    rn_frame_leave(stagingProducer);
    assert(rn_frame_available(reader));
}

static RedNaviMTLBuffer *rn_test_range_buffer(NSUInteger length, uintptr_t tag) {
    RedNaviMTLBuffer *buffer = [RedNaviMTLBuffer new];
    buffer->b = (rn_vk_buffer *)tag;
    buffer->len = length;
    buffer->implicitZeroDone = YES;
    return buffer;
}

#include "metal_nocopy_scatter_test.h"

static void test_blit_run_boundaries(void) {
    RedNaviMTLBuffer *src = rn_test_range_buffer(128, 0x8510), *dst = rn_test_range_buffer(128, 0x8520);
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:(id)src sourceOffset:0 toBuffer:(id)dst destinationOffset:16 size:8];
    [blit copyFromBuffer:(id)src sourceOffset:8 toBuffer:(id)dst destinationOffset:24 size:8];
    assert(cb->records.count == 1);
    RNFrameResources *frame = rn_frame_resources(cb->records);
    RNFrameResources *read = [RNFrameResources new];
    assert(frame && rn_reserve_buffer_range(read, dst, NO, 32, 4));
    assert(!rn_frame_access_conflict(frame, frame->writes, read, read->reads));
    assert(rn_reserve_buffer_range(read, dst, NO, 31, 1));
    assert(rn_frame_access_conflict(frame, frame->writes, read, read->reads));

    [blit updateFence:[[RedNaviMTLFence alloc] initWithDevice:nil]];
    [blit copyFromBuffer:(id)src sourceOffset:16 toBuffer:(id)dst destinationOffset:32 size:8];
    [blit copyFromBuffer:(id)src sourceOffset:28 toBuffer:(id)dst destinationOffset:40 size:8];
    [blit copyFromBuffer:(id)src sourceOffset:36 toBuffer:(id)dst destinationOffset:52 size:8];
    [blit copyFromBuffer:(id)src sourceOffset:44 toBuffer:(id)dst destinationOffset:60 size:8];
    assert(cb->records.count == 3); // first copy, fence, packed run
    RNBlit *run = cb->records.lastObject;
    assert(run->regionCount == 3 && run->regions[2].size == 16);
    frame = rn_frame_resources(@[run]);
    assert(frame && frame->accessCount == 6);
    // The source and destination holes differ. Neither may cause a false
    // conflict, and a conflict at the extended tail must not be missed.
    RNFrameResources *holes = [RNFrameResources new];
    assert(rn_reserve_buffer_range(holes, src, YES, 24, 4) && rn_reserve_buffer_range(holes, dst, NO, 48, 4));
    assert(!rn_frame_access_conflict(frame, frame->reads, holes, holes->writes));
    assert(!rn_frame_access_conflict(frame, frame->writes, holes, holes->reads));
    assert(rn_reserve_buffer_range(holes, src, YES, 51, 1) && rn_reserve_buffer_range(holes, dst, NO, 67, 1));
    assert(rn_frame_access_conflict(frame, frame->reads, holes, holes->writes));
    assert(rn_frame_access_conflict(frame, frame->writes, holes, holes->reads));
    [blit endEncoding];
    blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:(id)src sourceOffset:52 toBuffer:(id)dst destinationOffset:68 size:8];
    [blit copyFromBuffer:(id)src sourceOffset:72 toBuffer:(id)dst destinationOffset:72 size:8];
    assert(cb->records.count == 5); // encoder boundary, then overlapping destination
    [blit fillBuffer:(id)dst range:NSMakeRange(96, 8) value:1];
    [blit fillBuffer:(id)dst range:NSMakeRange(104, 8) value:1];
    [blit fillBuffer:(id)dst range:NSMakeRange(112, 8) value:2];
    [blit fillBuffer:(id)dst range:NSMakeRange(120, 12) value:2]; // invalid tail
    assert(cb->records.count == 8 && ((RNBlit *)cb->records.lastObject)->doff == 120);
    [blit endEncoding];

    NSUInteger (^pair)(NSUInteger, NSUInteger) = ^NSUInteger(NSUInteger offset, NSUInteger size) {
        RedNaviMTLCommandBuffer *commands = rn_test_command_buffer();
        id<MTLBlitCommandEncoder> encoder = [commands blitCommandEncoder];
        [encoder copyFromBuffer:(id)src sourceOffset:offset toBuffer:(id)dst destinationOffset:0 size:size];
        [encoder copyFromBuffer:(id)src sourceOffset:offset + size toBuffer:(id)dst destinationOffset:size size:8];
        [encoder endEncoding];
        return commands->records.count;
    };
    assert(pair(0, 8) == 1 && pair(1, 8) == 2 && pair(0, 0) == 2 && pair(NSUIntegerMax - 3, 4) == 2);
    src->implicitZeroDone = NO;
    assert(pair(0, 8) == 2);
    src->implicitZeroDone = YES;
    src->userPtr = (void *)(uintptr_t)0x10;
    assert(pair(0, 8) == 2);
    src->userPtr = NULL;
    dst->b = src->b;
    assert(pair(0, 8) == 2);
    dst->b = (rn_vk_buffer *)(uintptr_t)0x8520;
    dst->heapOwner = [RedNaviMTLHeap new];
    assert(pair(0, 8) == 2);
    src->b = dst->b = NULL;
}

// Time only frame construction and whole-buffer reservations (no ICD or GPU).
static void bench_buffer_reservations(unsigned unique, unsigned rounds) {
    RedNaviMTLBuffer *buffers[128];
    assert(unique <= 128);
    for (unsigned i = 0; i < unique; i++) buffers[i] = rn_test_range_buffer(4096, 0);
    uint64_t times[101];
    for (int sample = -5; sample < 101; sample++) @autoreleasepool {
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        RNFrameResources *frame = [[RNFrameResources alloc] initFast];
        for (unsigned j = 0; j < rounds; j++)
            for (unsigned i = 0; i < unique; i++)
                if (!rn_reserve_buffer(frame, buffers[i], NO)) abort();
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        assert(frame->accessCount == unique);
        if (sample >= 0) times[sample] = elapsed;
    }
    qsort_b(times, 101, sizeof(*times), ^int(const void *a, const void *b) {
        uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
        return (x > y) - (x < y);
    });
    printf("%u buffers x %u rounds: p50 %.2f us, p95 %.2f us\n",
           unique, rounds, times[50] / 1000.0, times[95] / 1000.0);
}

// Keep the buffers alive across samples. Time the access log and membership
// sets separately from the first conflict check, which may build an index.
static void bench_range_reservations(unsigned count, BOOL distinct) {
    RedNaviMTLBuffer *buffers[4096];
    const unsigned unique = distinct ? count : 1;
    assert(unique <= sizeof(buffers) / sizeof(*buffers));
    for (unsigned i = 0; i < unique; i++) buffers[i] = rn_test_range_buffer(count * 512, 0);
    uint64_t build[RNBenchSamples], lifetime[RNBenchSamples];
    for (int k = -RNBenchWarmup; k < RNBenchSamples; k++) {
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t ready;
        @autoreleasepool {
            RNFrameResources *frame = [[RNFrameResources alloc] initFast];
            for (unsigned i = 0; i < count; i++)
                assert(rn_reserve_buffer_range(frame, buffers[distinct ? i : 0], YES, i * 512, 256));
            ready = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            assert(frame->writes.count == unique);
        }
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (k >= 0) { build[k] = ready - start; lifetime[k] = end - start; }
    }
    printf("%u ranges on %u buffers (p50/p95 us):", count, unique);
    bench_percentiles("build", build, 1);
    bench_percentiles("through-release", lifetime, 1);
    puts("");
}

// Time only allocation and initialization. Poison the whole logical buffer
// before returning it, so a cache hit cannot pass by leaving old data intact.
static void bench_buffer_init(id<MTLDevice> device, NSUInteger bytes, BOOL copy) {
    NSMutableData *reference = [NSMutableData dataWithLength:bytes];
    uint8_t *src = reference.mutableBytes;
    if (copy) for (NSUInteger i = 0; i < bytes; i++) src[i] = (uint8_t)(i * 17u + (i >> 8));
    uint64_t create[RNBenchSamples];
    for (int k = -RNBenchWarmup; k < RNBenchSamples; k++) @autoreleasepool {
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        id<MTLBuffer> buffer = copy ? [device newBufferWithBytes:src length:bytes options:MTLResourceStorageModeShared]
                                    : [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        assert(buffer.length == bytes && buffer.contents && !memcmp(buffer.contents, src, bytes));
        memset(buffer.contents, 0xa5, bytes);
        if (k >= 0) create[k] = end - start;
    }
    printf("%lu bytes %s (p50/p95 us):", (unsigned long)bytes, copy ? "copy" : "zero");
    bench_percentiles("create", create, 1);
    puts("");
}

// Leave gaps so the planner must reserve each byte range. SwiftShader supplies
// valid buffer lengths for dependency checks; nothing is submitted.
static void bench_blit_frames(id<MTLDevice> device, unsigned count, BOOL distinct, BOOL signal) {
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    const NSUInteger length = distinct ? 256 : count * 512;
    const unsigned pairs = distinct ? count : 1;
    for (unsigned i = 0; i < pairs; i++) {
        id<MTLBuffer> src = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
        assert(src && dst);
        for (NSUInteger off = 0; off < length; off += 512)
            [blit copyFromBuffer:src sourceOffset:off toBuffer:dst destinationOffset:off size:256];
    }
    [blit endEncoding];
    if (signal) [cb encodeSignalEvent:[device newEvent] value:1];
    uint64_t build[RNBenchSamples], lifetime[RNBenchSamples];
    for (int k = -RNBenchWarmup; k < RNBenchSamples; k++) {
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t ready;
        @autoreleasepool {
            RNFrameResources *frame = rn_prepare_frame((id)cb);
            ready = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            assert(frame && frame->hasBlit && frame->gpuDependencySafe == signal && frame->accessCount == 2 * count);
            assert(frame->reads.count == pairs && frame->writes.count == pairs);
        }
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (k >= 0) { build[k] = ready - start; lifetime[k] = end - start; }
    }
    printf("%u copies on %u buffers%s (p50/p95 us):", count, 2 * pairs, signal ? " + signal" : "");
    bench_percentiles("build", build, 1);
    bench_percentiles("through-release", lifetime, 1);
    puts("");
}

static void bench_blit_runs(id<MTLCommandQueue> queue, unsigned count, BOOL fill, BOOL gaps) {
    enum { bytes = 256, srcStart = 32, dstStart = 64 };
    const NSUInteger step = gaps ? 2 * bytes : bytes;
    const NSUInteger length = dstStart + count * step + 32;
    id<MTLBuffer> src = [queue.device newBufferWithLength:length options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [queue.device newBufferWithLength:length options:MTLResourceStorageModeShared];
    NSMutableData *expected = [NSMutableData dataWithLength:length];
    uint8_t *input = src.contents, *output = dst.contents, *want = expected.mutableBytes;
    assert(input && output && want);
    for (NSUInteger i = 0; i < length; i++) input[i] = (uint8_t)(i * 17 + (i >> 8));
    memset(want, 0xa5, length);
    for (unsigned i = 0; i < count; i++) {
        if (fill) memset(want + dstStart + i * step, 0x37, bytes);
        else memcpy(want + dstStart + i * step, input + srcStart + i * step, bytes);
    }
    uint64_t encode[RNBenchSamples], complete[RNBenchSamples], released[RNBenchSamples];
    NSUInteger records = 0;
    for (int k = -RNBenchWarmup; k < RNBenchSamples; k++) {
        memset(output, 0xa5, length);
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t ready, end;
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            for (unsigned i = 0; i < count; i++) {
                if (fill) [blit fillBuffer:dst range:NSMakeRange(dstStart + i * step, bytes) value:0x37];
                else [blit copyFromBuffer:src sourceOffset:srcStart + i * step toBuffer:dst
                       destinationOffset:dstStart + i * step size:bytes];
            }
            [blit endEncoding];
            ready = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            [cb commit];
            [cb waitUntilCompleted];
            end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            assert(cb.status == MTLCommandBufferStatusCompleted);
            records = ((RedNaviMTLCommandBuffer *)cb)->records.count;
        }
        const uint64_t drained = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        assert(!memcmp(output, want, length));
        if (k >= 0) { encode[k] = ready - start; complete[k] = end - start; released[k] = drained - start; }
    }
    printf("%u %s %s, %lu records (p50/p95 us):", count, gaps ? "gapped" : "adjacent", fill ? "fills" : "copies", (unsigned long)records);
    bench_percentiles("encode", encode, 1);
    bench_percentiles("through-completion", complete, 1);
    bench_percentiles("through-pool-drain", released, 1);
    puts("");
}

static void bench_frame_conflict(unsigned writes, unsigned reads, BOOL shared, BOOL exact) {
    RNFrameResources *pending = [[RNFrameResources alloc] initFast], *next = [[RNFrameResources alloc] initFast];
    RedNaviMTLBuffer *last = nil;
    for (unsigned i = 0; i < writes; i++) {
        last = rn_test_range_buffer(4096, 0);
        assert(rn_reserve_buffer_span(pending, last, YES, 0, 256, exact));
    }
    for (unsigned i = 0; i < reads; i++) {
        RedNaviMTLBuffer *b = shared && i + 1 == reads ? last : rn_test_range_buffer(4096, 0);
        assert(rn_reserve_buffer_span(next, b, NO, 0, 256, exact));
    }
    unsigned hits = 0;
    const unsigned rounds = 8192;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned i = 0; i < rounds; i++)
        hits += rn_frame_access_conflict(pending, pending->writes, next, next->reads);
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    assert(hits == (shared ? rounds : 0));
    printf("%u writers x %u readers, %s %s: %.1f ns/check\n", writes, reads, exact ? "range" : "whole",
           shared ? "hit" : "miss", (double)elapsed / rounds);
    if (!shared) {
        start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < rounds; i++) {
            BOOL saw = NO;
            if (!rn_same_queue_conflict_safe(pending, pending->writes, next, next->reads, YES, NO, &saw) || saw) abort();
        }
        elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        printf("%u writers x %u readers, %s same-queue miss: %.1f ns/check\n",
               writes, reads, exact ? "range" : "whole", (double)elapsed / rounds);
    }
}

static RNFrameResources *rn_test_buffer_copy_frame(RedNaviMTLBuffer *src, RedNaviMTLBuffer *dst, NSUInteger soff, NSUInteger doff, NSUInteger size) {
    RNBlit *copy = [RNBlit new];
    copy->kind = 3;
    copy->sb = src;
    copy->db = dst;
    copy->soff = soff;
    copy->doff = doff;
    copy->size = size;
    return rn_frame_resources(@[copy]);
}

typedef enum { RNBenchDisjoint, RNBenchFirstHit, RNBenchSeparate } RNRangeCase;

static void bench_range_checks(unsigned count, BOOL distinct, RNRangeCase scenario) {
    uint64_t cold[RNBenchSamples], warm[RNBenchSamples], same[RNBenchSamples];
    const BOOL hit = scenario == RNBenchFirstHit;
    const unsigned iterations = hit ? 64 : MAX(4u, 131072u / (count * count));
    for (int k = -RNBenchWarmup; k < RNBenchSamples; k++) @autoreleasepool {
        RNFrameResources *a = [RNFrameResources new], *b = [RNFrameResources new];
        RedNaviMTLBuffer *buf = nil;
        for (unsigned i = 0; i < count; i++) {
            if (!buf || distinct) buf = rn_test_range_buffer(count * 512, 0);
            assert(rn_reserve_buffer_range(a, buf, YES, i * 512, 256));
            RedNaviMTLBuffer *read = scenario == RNBenchSeparate ? rn_test_range_buffer(count * 512, 0) : buf;
            assert(rn_reserve_buffer_range(b, read, NO, hit && !i ? 0 : i * 512 + 256, 256));
        }
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        assert(rn_frame_access_conflict(a, a->writes, b, b->reads) == hit);
        uint64_t first = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < iterations; i++)
            assert(rn_frame_access_conflict(a, a->writes, b, b->reads) == hit);
        uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < iterations; i++) {
            BOOL saw = NO;
            // Mock buffers have no device backing, so a hit cannot chain.
            assert(rn_same_queue_conflict_safe(a, a->writes, b, b->reads, YES, NO, &saw) == !hit && saw == hit);
        }
        uint64_t queued = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (k >= 0) { cold[k] = first - start; warm[k] = end - first; same[k] = queued - end; }
        assert(rn_reserve_buffer_range(b, buf, NO, count * 512 - 257, 4));
        assert(rn_frame_access_conflict(a, a->writes, b, b->reads));
    }
    printf("%u x %u %s ranges on %u shared buffers (p50/p95 us):", count, count, hit ? "first-hit" : "disjoint",
           scenario == RNBenchSeparate ? 0 : distinct ? count : 1);
    bench_percentiles("first", cold, 1);
    bench_percentiles("repeat", warm, iterations);
    bench_percentiles("same-queue", same, iterations);
    puts("");
}

static RNFrameResources *rn_test_buffer_fill_frame(RedNaviMTLBuffer *dst, NSUInteger offset, NSUInteger size) {
    RNBlit *fill = [RNBlit new];
    fill->kind = 4;
    fill->db = dst;
    fill->doff = offset;
    fill->size = size;
    return rn_frame_resources(@[fill]);
}

static void rn_test_frame_pair_availability(RNFrameResources *pending, RNFrameResources *next, BOOL expect) {
    assert(pending && next);
    rn_frame_enter(pending);
    assert(rn_frame_available(next) == expect);
    rn_frame_leave(pending);
}

static void test_buffer_reservation_lifetime(void) {
    __weak RedNaviMTLBuffer *readRoot = nil;
    __weak RedNaviMTLBuffer *writeRoot = nil;
    @autoreleasepool {
        RNFrameResources *pending = [[RNFrameResources alloc] initFast];
        @autoreleasepool {
            RedNaviMTLBuffer *src = rn_test_range_buffer(4096, 0), *dst = rn_test_range_buffer(4096, 0);
            readRoot = src;
            writeRoot = dst;
            for (unsigned i = 0; i < 256; i++) {
                assert(rn_reserve_buffer_range(pending, src, NO, i * 16, 8));
                assert(rn_reserve_buffer_range(pending, dst, YES, i * 16, 8));
            }
        }
        // No caller or command record owns these buffers any more.
        assert(readRoot && writeRoot);
        RNFrameResources *next = [[RNFrameResources alloc] initFast];
        for (unsigned i = 0; i < 256; i++)
            assert(rn_reserve_buffer_range(next, writeRoot, NO, i * 16 + 8, 8));
        rn_test_frame_pair_availability(pending, next, YES);
        // Grow an already indexed log, then touch the last byte of a read.
        assert(rn_reserve_buffer_range(next, readRoot, YES, 4087, 1));
        rn_test_frame_pair_availability(pending, next, NO);
    }
    assert(!readRoot && !writeRoot);
}

static void test_large_buffer_range_hazards(void) {
    RedNaviMTLBuffer *shared = rn_test_range_buffer(256 * 256, 0);
    RNFrameResources *a = [RNFrameResources new], *b = [RNFrameResources new];
    for (unsigned i = 0; i < 256; i++) {
        // Adjacent writes, gaps, and overlapping reads in different orders.
        const NSUInteger x = ((i * 73) % 256) * 256, y = (255 - i) * 256;
        assert(rn_reserve_buffer_range(a, shared, YES, x + 32, 32));
        assert(rn_reserve_buffer_range(a, shared, YES, x, 32));
        assert(rn_reserve_buffer_range(a, shared, NO, x + 64, 128));
        assert(rn_reserve_buffer_range(b, shared, NO, y + 64, 64));
        assert(rn_reserve_buffer_range(b, shared, YES, y + 192, 64));
    }
    rn_test_frame_pair_availability(a, b, YES);
    rn_test_frame_pair_availability(b, a, YES);
    BOOL saw = NO;
    assert(rn_same_queue_conflict_safe(a, a->writes, b, b->reads, YES, NO, &saw) && !saw);
    // Adding a reservation after a check must not leave a cached false negative.
    assert(rn_reserve_buffer_range(b, shared, NO, shared->len - 193, 1));
    rn_test_frame_pair_availability(a, b, NO);
    assert(!rn_same_queue_conflict_safe(a, a->writes, b, b->reads, YES, NO, &saw) && saw);

    RNFrameResources *many = [RNFrameResources new], *other = [RNFrameResources new];
    RedNaviMTLBuffer *last = nil;
    for (unsigned i = 0; i < 512; i++) {
        last = rn_test_range_buffer(1024, 0);
        assert(rn_reserve_buffer_range(many, last, NO, 0, 512));
        assert(rn_reserve_buffer_range(other, last, YES, 512, 512));
    }
    rn_test_frame_pair_availability(many, other, YES);
    // An overflowing range must cover the entire buffer, even after indexing.
    assert(rn_reserve_buffer_range(many, last, NO, NSUIntegerMax - 1, 8));
    rn_test_frame_pair_availability(many, other, NO);
    // An empty reservation forces a linear check, without losing that conflict.
    assert(rn_reserve_buffer_range(other, last, YES, 0, 0));
    rn_test_frame_pair_availability(many, other, NO);

    RNFrameResources *implicit = [RNFrameResources new];
    for (unsigned i = 0; i < 256; i++) assert(rn_reserve_buffer_range(implicit, last, YES, 512, 1));
    RNFrameResources *precise = [RNFrameResources new];
    for (unsigned i = 0; i < 256; i++) assert(rn_reserve_buffer_range(precise, last, NO, 0, 1));
    rn_test_frame_pair_availability(precise, implicit, YES);
    last->implicitZeroDone = NO; // The first GPU touch can zero the entire buffer.
    assert(rn_reserve_buffer_range(precise, last, NO, 0, 1));
    rn_test_frame_pair_availability(precise, implicit, NO);
}

static void test_disjoint_buffer_sets(void) {
    RNFrameResources *a = [[RNFrameResources alloc] initFast], *b = [[RNFrameResources alloc] initFast];
    RNFrameResources *other = [[RNFrameResources alloc] initFast];
    RedNaviMTLBuffer *late = rn_test_range_buffer(512, 0x8510);
    for (unsigned i = 0; i < 192; i++) {
        RedNaviMTLBuffer *dst = rn_test_range_buffer(512, 0);
        assert(rn_reserve_buffer_range(a, dst, YES, 0, 64));
        if (i >= 160) continue;
        RedNaviMTLBuffer *src = rn_test_range_buffer(512, 0);
        assert(rn_reserve_buffer_range(a, src, NO, 0, 64));
        assert(rn_reserve_buffer_range(b, src, NO, 0, 64));
        assert(rn_reserve_buffer_range(other, rn_test_range_buffer(512, 0), NO, 0, 64));
    }
    assert(rn_reserve_buffer_range(a, late, YES, 64, 64));
    assert(rn_reserve_buffer_range(a, late, YES, 128, 64));
    // Swapping the smaller set into the scan must not turn shared reads into writes.
    rn_test_frame_pair_availability(a, b, YES);
    rn_test_frame_pair_availability(b, a, YES);
    assert(rn_reserve_buffer_range(b, late, NO, 192, 64));
    rn_test_frame_pair_availability(a, b, YES);
    BOOL saw = NO;
    assert(rn_same_queue_conflict_safe(a, a->writes, b, b->reads, YES, NO, &saw) && !saw);
    assert(rn_reserve_buffer_range(b, late, NO, 191, 1));
    rn_test_frame_pair_availability(a, b, NO);
    assert(rn_same_queue_conflict_safe(a, a->writes, b, b->reads, YES, NO, &saw) && saw);
    saw = NO;
    assert(!rn_same_queue_conflict_safe(b, b->reads, a, a->writes, NO, YES, &saw) && saw);
    late->b = NULL;

    // Two reservations per root can mask a missing key if log length is
    // mistaken for the number of distinct set members.
    assert(rn_reserve_buffer_range(other, other->reads.anyObject, NO, 64, 64));
    rn_test_frame_pair_availability(a, other, YES);
    [a->writes addObject:@0x8610];
    [other->reads addObject:@0x8610];
    rn_test_frame_pair_availability(a, other, NO);
    assert(!rn_same_queue_conflict_safe(a, a->writes, other, other->reads, YES, NO, &saw));
}

static void test_indexed_buffer_sets(void) {
    RNFrameResources *a = [RNFrameResources new], *b = [RNFrameResources new];
    RedNaviMTLBuffer *roots[256];
    for (unsigned i = 0; i < 256; i++) {
        roots[i] = rn_test_range_buffer(256, 0);
        assert(rn_reserve_buffer_range(a, roots[i], YES, 128, 64));
        assert(rn_reserve_buffer_range(a, roots[i], YES, 0, 32));
        if (i % 3) assert(rn_reserve_buffer_range(a, roots[i], NO, 64, 32));
    }
    for (unsigned i = 0; i < 256; i++) {
        RedNaviMTLBuffer *root = roots[(i * 73) % 256];
        // Overlapping reads and writes adjacent to both sides of a gap.
        if (i % 5) assert(rn_reserve_buffer_range(b, root, NO, 32, 96));
        if (i % 7) assert(rn_reserve_buffer_range(b, root, YES, 192, 64));
    }
    RedNaviMTLBuffer *raw = rn_test_range_buffer(256, 0x8500);
    assert(rn_reserve_buffer_range(a, raw, YES, 128, 128));
    assert(rn_reserve_buffer_range(b, raw, NO, 0, 128));
    rn_test_frame_pair_availability(a, b, YES);
    rn_test_frame_pair_availability(b, a, YES);
    // Reindex only the consumer. A shared-buffer RAW can chain but a WAR
    // on that same buffer cannot. Other set intersections stay disjoint.
    assert(rn_reserve_buffer_range(b, raw, NO, 127, 2));
    rn_test_frame_pair_availability(a, b, NO);
    assert(!rn_frame_access_conflict(a, a->writes, b, b->writes));
    assert(!rn_frame_access_conflict(a, a->reads, b, b->writes));
    BOOL saw = NO;
    assert(rn_same_queue_conflict_safe(a, a->writes, b, b->reads, YES, NO, &saw) && saw);
    saw = NO;
    assert(!rn_same_queue_conflict_safe(b, b->reads, a, a->writes, NO, YES, &saw) && saw);
    raw->options = MTLResourceStorageModePrivate;
    saw = NO;
    assert(rn_same_queue_conflict_safe(b, b->reads, a, a->writes, NO, YES, &saw) && saw);
    // An ordered dependency cannot hide another root with no device backing.
    assert(rn_reserve_buffer_range(b, roots[219], NO, 31, 1));
    assert(!rn_same_queue_conflict_safe(a, a->writes, b, b->reads, YES, NO, &saw));
    raw->b = NULL;

    // One probe into an otherwise large frame uses the indexed point lookup.
    RNFrameResources *narrow = [RNFrameResources new];
    for (unsigned i = 0; i < 256; i++)
        assert(rn_reserve_buffer_range(narrow, roots[i], YES, 192, 64));
    assert(rn_reserve_buffer_range(narrow, roots[127], NO, 32, 96));
    assert(!rn_frame_access_conflict(a, a->writes, narrow, narrow->reads));
    assert(rn_reserve_buffer_range(narrow, roots[127], NO, 128, 1));
    assert(rn_frame_access_conflict(a, a->writes, narrow, narrow->reads));

    // Adding a non-buffer key must not disappear behind existing indexes.
    [a->reads addObject:@0x8600];
    [b->writes addObject:@0x8600];
    assert(rn_frame_access_conflict(a, a->reads, b, b->writes));
    assert(!rn_same_queue_conflict_safe(a, a->reads, b, b->writes, NO, YES, &saw));
}

static void test_buffer_range_hazards(void) {
    RedNaviMTLBuffer *sourceA = rn_test_range_buffer(4096, 0x8100);
    RedNaviMTLBuffer *sourceB = rn_test_range_buffer(4096, 0x8200);
    RedNaviMTLBuffer *shared = rn_test_range_buffer(4096, 0x8300);
    RedNaviMTLBuffer *sink = rn_test_range_buffer(4096, 0x8400);

    RNFrameResources *scan = rn_test_buffer_copy_frame(sourceA, shared, 128, 512, 256);
    assert(scan && scan->accessCount == 2);
    const RNBufferAccess *read = NULL, *write = NULL;
    for (NSUInteger i = 0; i < scan->accessCount; i++) {
        const RNBufferAccess *access = &scan->bufferAccesses[i];
        if (access->write) write = access;
        else read = access;
    }
    assert(read && read->exact && read->start == 128 && read->end == 384);
    assert(write && write->exact && write->start == 512 && write->end == 768);

    RNFrameResources *write0 = rn_test_buffer_copy_frame(sourceA, shared, 0, 0, 256);
    RNFrameResources *overlapWrite = rn_test_buffer_fill_frame(shared, 128, 256);
    RNFrameResources *adjacentWrite = rn_test_buffer_fill_frame(shared, 256, 256);
    RNFrameResources *overlapRead = rn_test_buffer_copy_frame(shared, sink, 255, 0, 256);
    RNFrameResources *adjacentRead = rn_test_buffer_copy_frame(shared, sink, 256, 0, 256);
    assert(overlapWrite && adjacentWrite && overlapRead && adjacentRead);
    rn_test_frame_pair_availability(write0, overlapWrite, NO);
    rn_test_frame_pair_availability(write0, adjacentWrite, YES);
    rn_test_frame_pair_availability(write0, overlapRead, NO);
    rn_test_frame_pair_availability(write0, adjacentRead, YES);

    RNFrameResources *read0 = rn_test_buffer_copy_frame(shared, sink, 0, 0, 256);
    RNFrameResources *readSame = rn_test_buffer_copy_frame(shared, sourceB, 128, 0, 256);
    rn_test_frame_pair_availability(read0, readSame, YES);
    rn_test_frame_pair_availability(read0, overlapWrite, NO);
    rn_test_frame_pair_availability(read0, adjacentWrite, YES);

    RNFrameResources *multi = [RNFrameResources new];
    assert(rn_reserve_buffer_range(multi, shared, YES, 0, 128));
    assert(rn_reserve_buffer_range(multi, shared, YES, 256, 128));
    RNFrameResources *between = rn_test_buffer_fill_frame(shared, 128, 128);
    RNFrameResources *across = rn_test_buffer_fill_frame(shared, 64, 256);
    rn_test_frame_pair_availability(multi, between, YES);
    rn_test_frame_pair_availability(multi, across, NO);

    // A precise read must not absorb a later whole read, nor a whole read a
    // later whole write. Repeated bindings of the same kind add no hazards.
    RNFrameResources *mixed = [[RNFrameResources alloc] initFast];
    assert(rn_reserve_buffer(mixed, sourceA, NO));
    assert(rn_reserve_buffer_range(mixed, shared, NO, 0, 64));
    assert(rn_reserve_buffer(mixed, sourceA, NO));
    assert(mixed->accessCount == 2);
    rn_test_frame_pair_availability(mixed, between, YES);
    assert(rn_reserve_buffer(mixed, shared, NO));
    assert(rn_reserve_buffer(mixed, shared, NO));
    rn_test_frame_pair_availability(mixed, between, NO);
    rn_test_frame_pair_availability(mixed, adjacentRead, YES);
    assert(rn_reserve_buffer(mixed, shared, YES));
    assert(rn_reserve_buffer(mixed, shared, YES));
    assert(mixed->accessCount == 4);
    rn_test_frame_pair_availability(mixed, adjacentRead, NO);

    RNFrameResources *zero = rn_test_buffer_fill_frame(shared, 512, 0);
    rn_test_frame_pair_availability(write0, zero, YES);

    shared->implicitZeroDone = NO;
    RNFrameResources *implicitZero = rn_test_buffer_fill_frame(shared, 256, 256);
    assert(implicitZero && implicitZero->accessCount == 1);
    assert(!implicitZero->bufferAccesses[0].exact);
    rn_test_frame_pair_availability(write0, implicitZero, NO);
    shared->implicitZeroDone = YES;

    // A shader or unknown operation still reserves the whole object. Even a
    // provably disjoint copy may not overlap that conservative access.
    RNFrameResources *conservative = [RNFrameResources new];
    assert(rn_reserve_buffer(conservative, shared, NO));
    rn_test_frame_pair_availability(write0, conservative, NO);
    // A whole/range intersection on one queue still needs a GPU predecessor
    // for a shared-buffer read. A shared-buffer write cannot chain this way.
    BOOL saw = NO;
    assert(rn_same_queue_conflict_safe(write0, write0->writes, conservative, conservative->reads, YES, NO, &saw) && saw);
    saw = NO;
    assert(!rn_same_queue_conflict_safe(conservative, conservative->reads, write0, write0->writes, NO, YES, &saw));
    saw = NO;
    assert(rn_same_queue_conflict_safe(write0, write0->writes, adjacentRead, adjacentRead->reads, YES, NO, &saw) && !saw);

    // Probe the large producer set from the consumer side. Its size must
    // not change which frame writes the shared buffer, or bridge a range gap.
    RNFrameResources *many = [[RNFrameResources alloc] initFast];
    for (unsigned i = 0; i < 16; i++) {
        RedNaviMTLBuffer *other = rn_test_range_buffer(4096, 0);
        assert(rn_reserve_buffer(many, other, NO) && rn_reserve_buffer(many, other, YES));
    }
    assert(rn_reserve_buffer_range(many, shared, NO, 0, 256));
    assert(rn_reserve_buffer_range(many, shared, YES, 0, 256));
    saw = NO;
    assert(rn_same_queue_conflict_safe(many, many->writes, overlapRead, overlapRead->reads, YES, NO, &saw) && saw);
    assert(!rn_same_queue_conflict_safe(many, many->reads, overlapWrite, overlapWrite->writes, NO, YES, &saw));
    rn_test_frame_pair_availability(many, adjacentWrite, YES);

    // An out-of-range request fails closed to the whole-object rule. The
    // command will report the invalid range at execution; the planner must not
    // treat it as a precise empty or clipped access.
    RNFrameResources *invalid = rn_test_buffer_fill_frame(shared, 4090, 16);
    assert(invalid && invalid->accessCount == 1);
    assert(!invalid->bufferAccesses[0].exact);
    rn_test_frame_pair_availability(write0, invalid, NO);

    // Distinct buffer objects can reuse the same range once their heap
    // permits aliasing. Exact spans alone are insufficient across those roots.
    RedNaviMTLHeap *heap = [RedNaviMTLHeap new];
    sourceA->heapOwner = heap;
    sourceB->heapOwner = heap;
    RNFrameResources *heapFirst = rn_test_buffer_fill_frame(sourceA, 0, 128);
    RNFrameResources *heapSecond = rn_test_buffer_copy_frame(sourceB, sink, 0, 0, 128);
    rn_test_frame_pair_availability(heapFirst, heapSecond, YES);
    rn_heap_mark_aliased(heap);
    rn_test_frame_pair_availability(heapFirst, heapSecond, NO);
    rn_test_frame_pair_availability(heapFirst, adjacentWrite, YES);

    // Overlapping copies within one command are still rejected by the scan;
    // a disjoint copy through one root carries separate exact extents.
    RNBlit *selfOverlap = [RNBlit new];
    selfOverlap->kind = 3;
    selfOverlap->sb = shared;
    selfOverlap->db = shared;
    selfOverlap->soff = 0;
    selfOverlap->doff = 128;
    selfOverlap->size = 256;
    assert(!rn_frame_resources(@[selfOverlap]));
    RNBlit *selfDisjoint = [RNBlit new];
    selfDisjoint->kind = 3;
    selfDisjoint->sb = shared;
    selfDisjoint->db = shared;
    selfDisjoint->soff = 0;
    selfDisjoint->doff = 512;
    selfDisjoint->size = 256;
    RNFrameResources *selfFrame = rn_frame_resources(@[selfDisjoint]);
    assert(selfFrame && selfFrame->accessCount == 2);
    for (RedNaviMTLBuffer *buffer in @[sourceA, sourceB, shared, sink]) buffer->b = NULL;
}

static void test_sparse_draw_masks_and_nocopy(void) {
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    RNRenderPass *pass = [RNRenderPass new];
    RedNaviMTLRenderCommandEncoder *re = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:pass];
    RedNaviMTLRenderPipelineState *pso = [RedNaviMTLRenderPipelineState new];
    RedNaviMTLBuffer *vbuf29 = [RedNaviMTLBuffer new];
    RedNaviMTLBuffer *vbuf2 = [RedNaviMTLBuffer new];
    RedNaviMTLBuffer *texelBacking = [RedNaviMTLBuffer new];
    RedNaviMTLTexture *ftex50 = rn_test_texel_texture(texelBacking);
    RedNaviMTLSamplerState *fsamp14 = [RedNaviMTLSamplerState new];

    [re setRenderPipelineState:(id<MTLRenderPipelineState>)pso];
    [re setVertexBuffer:(id<MTLBuffer>)vbuf29 offset:64 atIndex:29];
    [re setVertexBuffer:(id<MTLBuffer>)vbuf2 offset:16 attributeStride:32 atIndex:2];
    [re setFragmentTexture:(id<MTLTexture>)ftex50 atIndex:50];
    [re setFragmentSamplerState:(id<MTLSamplerState>)fsamp14 atIndex:14];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re endEncoding];

    RNDraw *dw = pass->drawCount ? &pass->draws[pass->drawCount - 1] : NULL;
    assert(dw && dw->hasMasks);
    assert(dw->bufMask[0] == ((1u << 29) | (1u << 2)) && dw->bufMask[1] == 0);
    assert(dw->texMask[0] == 0 && dw->texMask[1] == (1ULL << 50));
    assert(dw->sampMask[0] == 0 && dw->sampMask[1] == (1u << 14));
    assert(dw->vstrideMask == (1u << 2) && dw->vstrides[2] == 32);

    NSSet *used = [cb noCopyBuffersUsedFrom:0];
    assert(used.count == 3 && [used containsObject:vbuf29] && [used containsObject:vbuf2] && [used containsObject:texelBacking]);

    // Revocation invalidates a binding, not the need to reject it on retry.
    const unsigned before = atomic_load_explicit(&g_nocopy_active, memory_order_acquire);
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) RedNaviMTLBuffer *tracked = [RedNaviMTLBuffer new];
        [tracked trackCallerStorage];
        [tracked markCallerMemoryGone];
        assert(tracked->userGone && !tracked.contents);
        assert(atomic_load_explicit(&g_nocopy_active, memory_order_acquire) == before + 1);
    }
    assert(atomic_load_explicit(&g_nocopy_active, memory_order_acquire) == before);
}

static int inline_air_main(const char *path, BOOL expectAvailable) {
    @autoreleasepool {
        NSData *bitcode = [NSData dataWithContentsOfFile:@(path)];
        if (!bitcode.length) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        id<MTLDevice> dev = (id)[NSObject new];
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = @"inline_probe"; f->type = MTLFunctionTypeKernel; f->bitcode = bitcode; f->dev = dev;
        if (!expectAvailable) {
            rn_air_inline_layout layout;
            char err[300] = "";
            const int rc = rn_air_get_inline_layout(NULL, bitcode.bytes, bitcode.length, "inline_probe", NULL, 0, 0, &layout, err, sizeof(err));
            const BOOL missing = strstr(err, "rn_air_inline_layout_v1") != NULL;
            if (!rc || layout.spans || [f newArgumentEncoderWithBufferIndex:0] || !missing) {
                fprintf(stderr, "expected a translator without rn_air_inline_layout_v1 (rc %d, err '%s')\n", rc, err);
                return 1;
            }
            puts("inline layout without the translator extension: unavailable as required");
            return 0;
        }
        unsigned metalIndex[RN_VK_MAX_BINDINGS], kind[RN_VK_MAX_BINDINGS], count[RN_VK_MAX_BINDINGS], ndesc = 0;
        NSString *why = nil;
        rn_vk_arg av[2] = {{0}, {0}};
        RedNaviMTLBuffer *shim = nil;
        const uint32_t trials[2][3] = {{7, 11, 13}, {5, 17, 23}};
        id<MTLArgumentEncoder> enc = [f newArgumentEncoderWithBufferIndex:0];
        if (!enc || enc.encodedLength != 32 || enc.alignment != 16) { fprintf(stderr, "no inline encoder for buffer 0 of inline_probe\n"); return 1; }
        if (![f newArgumentEncoderWithBufferIndex:0 reflection:NULL]) { fprintf(stderr, "no encoder through the reflection overload with NULL\n"); return 1; }
        {
            RedNaviMTLFunction *mixed = [RedNaviMTLFunction new];
            mixed->name = @"mixed_probe"; mixed->type = MTLFunctionTypeKernel; mixed->bitcode = bitcode; mixed->dev = dev;
            rn_air_inline_layout layout;
            char err[300] = "";
            const int rc = rn_air_get_inline_layout(NULL, bitcode.bytes, bitcode.length, "mixed_probe", NULL, 0, 0, &layout, err, sizeof(err));
            if (!rc || layout.spans || layout.count || !strstr(err, "more than inline constants") || [mixed newArgumentEncoderWithBufferIndex:0]) {
                fprintf(stderr, "a layout with a pointer was not refused as mixed (rc %d, err '%s')\n", rc, err);
                return 1;
            }
        }
        if ([f newArgumentEncoderWithBufferIndex:1] || [f newArgumentEncoderWithBufferIndex:2] || [f newArgumentEncoderWithBufferIndex:(NSUInteger)UINT32_MAX + 1]) {
            fprintf(stderr, "an encoder for a plain buffer or a wrong index\n");
            return 1;
        }
        void *memory = NULL;
        if (posix_memalign(&memory, 64, 96)) return 1;
        memset(memory, 0xEE, 96);
        uint8_t *bytes = memory;
        RedNaviMTLBuffer *buffer = rn_test_inline_buffer(dev, memory, 96, 0);
        [enc setArgumentBuffer:(id)buffer offset:32];
        uint8_t *p5 = [enc constantDataAtIndex:5], *p20 = [enc constantDataAtIndex:20], *p21 = [enc constantDataAtIndex:21];
        if (p5 != bytes + 32 || p20 != bytes + 48 || p21 != bytes + 52 || [enc constantDataAtIndex:6] || [enc constantDataAtIndex:22]) { fprintf(stderr, "wrong inline offsets\n"); return 1; }
        const uint32_t a = 0x11111111u, b = 0x22222222u, c = 0x33333333u;
        memcpy(p5, &a, 4); memcpy(p20, &b, 4); memcpy(p21, &c, 4);
        for (int i = 0; i < 96; i++) {
            const int rel = i - 32;
            const uint8_t want = (rel >= 0 && rel < 4) ? 0x11 : (rel >= 16 && rel < 20) ? 0x22 : (rel >= 20 && rel < 24) ? 0x33 : 0xEE;
            if (bytes[i] != want) { fprintf(stderr, "byte %d is %02x, want %02x\n", i, bytes[i], want); return 1; }
        }
        free(memory);
        puts("inline layout from AIR metadata (ids 5, 20, 21 at 0, 16, 20; length 32, alignment 16): OK");
    }
    return 0;
}

// Runs the translated inline_probe on the CPU ICD only (docs/M6_ARGUMENT_BUFFERS.md): the AIR is the separate metadata fixture, not Apple compiler output, and nothing here goes
// through Metal command submission. The argument buffer is encoded with the function's own encoder, bound as the translator numbers it, and the shader's sum is read back.
static int inline_execute_main(const char *path, const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        NSData *bitcode = [NSData dataWithContentsOfFile:@(path)];
        if (!bitcode.length) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        char error[256] = "";
        rn_vk *vk = rn_vk_open(dir, error, sizeof(error));
        if (!vk) { fprintf(stderr, "no device: %s\n", error); return 1; }
        void *instance = NULL, *physical = NULL, *gipa = NULL;
        rn_vk_vulkan_handles(vk, &instance, &physical, &gipa);
        rn_air_set_vk_device(instance, physical, gipa);
        int rc = 1;
        rn_vk_compute *c = NULL;
        rn_vk_buffer *in = NULL, *out = NULL;
        id<MTLDevice> dev = (id)[NSObject new];
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = @"inline_probe"; f->type = MTLFunctionTypeKernel; f->bitcode = bitcode; f->dev = dev;
        unsigned metalIndex[RN_VK_MAX_BINDINGS], kind[RN_VK_MAX_BINDINGS], count[RN_VK_MAX_BINDINGS], ndesc = 0;
        NSString *why = nil;
        rn_vk_arg av[2] = {{0}, {0}};
        RedNaviMTLBuffer *shim = nil;
        const uint32_t trials[2][3] = {{7, 11, 13}, {5, 17, 23}};
        id<MTLArgumentEncoder> enc = [f newArgumentEncoderWithBufferIndex:0];
        if (!enc || enc.encodedLength != 32 || enc.alignment != 16) { fprintf(stderr, "no inline encoder for inline_probe buffer 0\n"); goto done; }
        c = rn_build_compute_kernel(vk, f, nil, nil, NULL, 0, metalIndex, kind, count, &ndesc, NULL, NULL, NULL, NULL, &why);
        if (!c) { fprintf(stderr, "the translator or the CPU profile refused inline_probe: %s\n", why.UTF8String); goto done; }
        if (ndesc != 2 || count[0] != 1 || count[1] != 1) { fprintf(stderr, "unexpected bindings: %u descriptors\n", ndesc); goto done; }
        in = rn_vk_buffer_create(vk, 64);
        out = rn_vk_buffer_create(vk, 8);
        if (!in || !out) goto done;
        for (unsigned i = 0; i < 2; i++) {
            const unsigned k = kind[i] & 0xff;
            if (metalIndex[i] == 0 && (k == RN_VK_BUFFER || k == RN_VK_UNIFORM_BUFFER)) av[i].buffer = in;
            else if (metalIndex[i] == 1 && k == RN_VK_BUFFER) av[i].buffer = out;
            else { fprintf(stderr, "unrecognized binding %u: kind %u at Metal index %u\n", i, k, metalIndex[i]); goto done; }
        }
        shim = rn_test_inline_buffer(dev, rn_vk_buffer_contents(in), 64, 0);
        for (int t = 0; t < 2; t++) {
            memset(rn_vk_buffer_contents(in), 0xEE, 64);
            uint32_t *o = rn_vk_buffer_contents(out);
            o[0] = o[1] = 0xCAFEF00Du;
            [enc setArgumentBuffer:(id)shim offset:0];
            uint8_t *p5 = [enc constantDataAtIndex:5], *p20 = [enc constantDataAtIndex:20], *p21 = [enc constantDataAtIndex:21];
            if (!p5 || !p20 || !p21) goto done;
            memcpy(p5, &trials[t][0], 4); memcpy(p20, &trials[t][1], 4); memcpy(p21, &trials[t][2], 4);
            const uint32_t one[3] = {1, 1, 1};
            if (rn_vk_dispatch_threads(vk, c, av, one, one)) { fprintf(stderr, "dispatch failed\n"); goto done; }
            const uint32_t want = trials[t][0] + trials[t][1] + trials[t][2];
            if (o[0] != want || o[1] != 0xCAFEF00Du) { fprintf(stderr, "trial %d: sum %u (want %u), neighbour %08x\n", t, o[0], want, o[1]); goto done; }
        }
        puts("inline_probe on SwiftShader: sums 31 and 45 from encoder-written constants, neighbour word untouched");
        rc = 0;
done:
        if (c) rn_vk_compute_destroy(vk, c);
        if (in) rn_vk_buffer_destroy(vk, in);
        if (out) rn_vk_buffer_destroy(vk, out);
        rn_vk_close(vk);
        return rc;
    }
}

// A synthetic AIR fetch kernel (tests/host/metal_fetch_args.ll, not Apple compiler output) through the plug-in's own translation, on the SwiftShader CPU ICD only. The draws are
// one draw of 1, 2 and 3 overlapping instances (each reads what the instance before it wrote) and a LOAD pass: no Metal command submission is involved.
static int fetch_compare_pixels(const char *what, rn_vk_image *image, uint32_t outside, uint32_t inside) {
    const uint32_t *p = rn_vk_image_staging(image);
    if (!p) { fprintf(stderr, "%s: no staging copy\n", what); return 0; }
    for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) {
        const uint32_t want = (x >= 1 && x <= 2 && y >= 12 && y <= 13) ? inside : outside;
        if (p[y * 16 + x] != want) { fprintf(stderr, "%s: pixel (%u,%u) is %08x, want %08x\n", what, x, y, p[y * 16 + x], want); return 0; }
    }
    return 1;
}

// One checked pass: an accepted pass is submitted and finished, a refused one is aborted so no batch stays locked.
static int fetch_render_checked(rn_vk *vk, rn_vk_target *target, const rn_vk_draw *draw, const char *what) {
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    if (!batch) { fprintf(stderr, "%s: no render batch\n", what); return 0; }
    const int pass = rn_vk_render_pass_attachments(batch, target, 1, NULL, draw, 1);
    if (pass) { rn_vk_render_batch_abort(batch); fprintf(stderr, "%s: pass %d\n", what, pass); return 0; }
    if (rn_vk_render_batch_finish(batch)) { fprintf(stderr, "%s: submission failed\n", what); return 0; }
    return 1;
}

static int air_fetch_main(const char *path, const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        const char *gate = getenv("RN_MTL_FRAMEBUFFER_FETCH");
        if (!gate || !strcmp(gate, "0")) { fprintf(stderr, "unsupported: RN_MTL_FRAMEBUFFER_FETCH is not set\n"); return 2; }
        NSData *bitcode = [NSData dataWithContentsOfFile:@(path)];
        if (!bitcode.length) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        char error[256] = "";
        rn_vk *vk = rn_vk_open(dir, error, sizeof(error));
        if (!vk) { fprintf(stderr, "no device: %s\n", error); return 1; }
        int rc = 1;
        uint32_t *spv = NULL;
        size_t spvBytes = 0;
        rn_vk_image *image = NULL;
        rn_vk_render *pipe = NULL;
        void *instance = NULL, *physical = NULL, *gipa = NULL;
        rn_vk_vulkan_handles(vk, &instance, &physical, &gipa);
        const int deviceOrdered = rn_vk_supports_ordered_fetch(vk);
        if (!deviceOrdered) { fprintf(stderr, "unsupported: the device did not enable rasterization-order colour access\n"); goto done; }
        if (!rn_air_has_ordered_fetch_contract(NULL)) { fprintf(stderr, "the translator has no ordered fetch contract (rn_air_set_vk_device_features_v1)\n"); goto done; }
        rn_air_bind_vk_device(instance, physical, gipa, RN_AIR_VK_ORDERED_COLOR);
        if (!rn_air_ordered_fetch_active()) { fprintf(stderr, "the translator did not accept the ordered colour feature\n"); goto done; }
        {
        rn_air_attachment att = {.pixel_format = MTLPixelFormatBGRA8Unorm, .blending_enabled = 0, .write_mask = 15, .src_rgb = 1, .src_a = 1};
        rn_air_render_state rs = {.attachments = &att, .nattachments = 1, .raster_sample_count = 1, .rasterization_enabled = 1};
        rn_air_kernel_info info;
        memset(&info, 0, sizeof(info));
        char err[300] = "";
        if (rn_air_translate_stage_rp(NULL, RN_AIR_FRAGMENT, bitcode.bytes, bitcode.length, "fetch_rotate", NULL, 0, NULL, 0, &rs, &info, &spv, &spvBytes, err, sizeof(err))) {
            fprintf(stderr, "the translator refused fetch_rotate: %s\n", err);
            goto done;
        }
        if (info.binding_count != 1 || info.bindings[0].kind != RN_AIR_COLOR_INPUT || info.bindings[0].metal_index != 0) {
            fprintf(stderr, "expected exactly one colour input for colour 0, got %u bindings\n", info.binding_count);
            goto done;
        }
        rn_vk_binding input = {.binding = info.bindings[0].binding, .kind = RN_VK_INPUT_ATTACHMENT, .count = 1, .input_attachment_index = info.bindings[0].metal_index};
        unsigned counts[1] = {1};
        NSString *why = rn_apply_spv_counts(1, spv, spvBytes, &input, counts, 1);
        if (!why) why = rn_descriptors_ok(1, spv, spvBytes, &input, 1);
        rn_air_descriptor reflected[4];
        if (rn_air_spirv_descriptors(spv, spvBytes, reflected, 4) != 1 || reflected[0].set != 3 || reflected[0].binding != input.binding) { fprintf(stderr, "reflection does not show exactly one set 3 descriptor at the reflected binding\n"); goto done; }
        if (why || input.count != 1) { fprintf(stderr, "the translated fragment module does not match its binding: %s\n", why.UTF8String); goto done; }
        image = rn_vk_image_create(vk, RN_VK_BGRA8, 16, 16);
        rn_vk_render_desc desc = {.vs = (const uint32_t *)draw_vert_spv, .vs_bytes = sizeof(draw_vert_spv), .fs = spv, .fs_bytes = spvBytes,
            .nfbind = 1, .fbinds = &input, .ntargets = 1, .target_formats = {RN_VK_BGRA8}, .topology = 3, .blend = {{.write_mask = 15}}};
        pipe = image ? rn_vk_render_create(vk, &desc) : NULL;
        if (!pipe) { fprintf(stderr, "no pipeline for the translated module (%s)\n", rn_vk_image_last_error()); goto done; }
        {
            const rn_vk_arg viaImage[1] = {{.image = image}};
            rn_vk_draw draw = {.pipe = pipe, .vertex_count = 3, .instance_count = 1, .has_scissor = 1, .scissor = {1, 12, 2, 2}, .fargs = viaImage};
            const uint32_t green = 0xff00ff00, red = 0xffff0000, blue = 0xff0000ff;
            rn_vk_target target = {.image = image, .clear = 1, .color = {0, 1, 0, 1}};
            const struct { unsigned instances; uint32_t inside; const char *name; } cases[3] = {{1, red, "1 instance"}, {2, blue, "2 instances"}, {3, green, "3 instances"}};
            for (int c = 0; c < 3; c++) {
                draw.instance_count = cases[c].instances;
                if (!fetch_render_checked(vk, &target, &draw, cases[c].name) || !fetch_compare_pixels(cases[c].name, image, green, cases[c].inside)) goto done;
            }
            draw.instance_count = 2;                                    // blue inside after a clear ...
            if (!fetch_render_checked(vk, &target, &draw, "the clear pass")) goto done;
            target.clear = 0;                                           // ... then one instance in a separate pass that LOADs it: blue becomes green
            draw.instance_count = 1;
            if (!fetch_render_checked(vk, &target, &draw, "the load pass") || !fetch_compare_pixels("load pass", image, green, green)) goto done;
        }
        }
        puts("air-fetch: synthetic AIR fetch kernel, translated with the ordered contract, gives red/blue/green for 1/2/3 instances and green after a LOAD pass (SwiftShader CPU)");
        rc = 0;
done:
        if (pipe) rn_vk_render_destroy(vk, pipe);
        if (image) rn_vk_image_destroy(vk, image);
        if (spv) rn_air_free(spv, spvBytes);
        rn_vk_close(vk);
        return rc;
    }
}

// With a translator that lacks the optional symbol (the pinned one): the basic translation still works, and the ordered contract is neither offered nor active.
static int ordered_fetch_unavailable_main(const char *dir) {
    if (!rn_test_swiftshader_dir(dir)) return 2;
    char error[256] = "";
    rn_vk *vk = rn_vk_open(dir, error, sizeof(error));
    if (!vk) { fprintf(stderr, "no device: %s\n", error); return 1; }
    int rc = 1;
    void *instance = NULL, *physical = NULL, *gipa = NULL;
    rn_vk_vulkan_handles(vk, &instance, &physical, &gipa);
    if (!rn_air_available(NULL)) fprintf(stderr, "the translator is not available\n");
    else if (rn_air_has_ordered_fetch_contract(NULL)) fprintf(stderr, "this translator has the ordered fetch contract\n");
    else {
        rn_air_bind_vk_device(instance, physical, gipa, rn_vk_supports_ordered_fetch(vk) ? RN_AIR_VK_ORDERED_COLOR : 0);
        if (rn_air_ordered_fetch_active()) fprintf(stderr, "ordered fetch is active without the contract\n");
        else { puts("ordered fetch unavailable: the translator loads and offers no ordered contract, nothing is active"); rc = 0; }
    }
    rn_vk_close(vk);
    return rc;
}

// The synthetic AIR vertex and fragment functions through the plug-in's own pipeline builder (paired translation with the render state), render pass encoder, commit and
// texture readback, on the SwiftShader CPU ICD only. Not a system-installed plug-in, not Apple-produced shaders, not AMD hardware.
static int metal_fetch_pass(id<MTLCommandQueue> q, id pso, id tex, BOOL clear, NSUInteger instances, const char *what) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { fprintf(stderr, "%s: no encoder\n", what); return 0; }
    [enc setRenderPipelineState:pso];
    [enc setScissorRect:(MTLScissorRect){1, 12, 2, 2}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:instances];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s: command buffer status %ld: %s\n", what, (long)cb.status, cb.error.description.UTF8String ?: "-"); return 0; }
    return 1;
}

static int metal_fetch_read(const char *what, id<MTLTexture> tex, uint32_t outside, uint32_t inside) {
    uint32_t px[256];
    for (int i = 0; i < 256; i++) px[i] = 0xA5A5A5A5u;
    [tex getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    for (unsigned y = 0; y < 16; y++) for (unsigned x = 0; x < 16; x++) {
        const uint32_t want = (x >= 1 && x <= 2 && y >= 12 && y <= 13) ? inside : outside;
        if (px[y * 16 + x] != want) { fprintf(stderr, "%s: pixel (%u,%u) is %08x, want %08x\n", what, x, y, px[y * 16 + x], want); return 0; }
    }
    return 1;
}

static int metal_fetch_main(const char *vertPath, const char *fragPath, const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        const char *gate = getenv("RN_MTL_FRAMEBUFFER_FETCH");
        if (!gate || !strcmp(gate, "0")) { fprintf(stderr, "unsupported: RN_MTL_FRAMEBUFFER_FETCH is not set\n"); return 2; }
        NSData *vertBits = [NSData dataWithContentsOfFile:@(vertPath)], *fragBits = [NSData dataWithContentsOfFile:@(fragPath)];
        if (!vertBits.length || !fragBits.length) { fprintf(stderr, "cannot read the bitcode files\n"); return 1; }
        rn_vk *vk = rn_vk_shared();                                      // the production singleton, opened on the guarded directory; it stays open for the process
        if (!vk) { fprintf(stderr, "no device\n"); return 1; }
        if (!rn_vk_supports_ordered_fetch(vk)) { fprintf(stderr, "unsupported: the device did not enable rasterization-order colour access\n"); return 1; }
        RedNaviMTLFunction *vert = [RedNaviMTLFunction new], *frag = [RedNaviMTLFunction new];
        vert->name = @"fetch_vertex"; vert->type = MTLFunctionTypeVertex; vert->bitcode = vertBits;
        frag->name = @"fetch_rotate"; frag->type = MTLFunctionTypeFragment; frag->bitcode = fragBits;
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = (id)vert;
        rd.fragmentFunction = (id)frag;
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        NSError *error = nil;
        RedNaviMTLRenderPipelineState *pso = rn_render_pso_from_descriptor(nil, rd, NULL, &error);
        if (!pso || pso->dead) { fprintf(stderr, "the plug-in's pipeline builder refused the functions: %s\n", error.description.UTF8String ?: "dead pipeline"); return 1; }
        if (!rn_air_ordered_fetch_active()) { fprintf(stderr, "the translator did not accept the ordered fetch contract (checked after the build)\n"); return 1; }
        {   // fixed-function blending on a fetch pipeline is refused, and a refusal is not an earlier pipeline reused
            MTLRenderPipelineDescriptor *blended = [rd copy];
            blended.colorAttachments[0].blendingEnabled = YES;
            blended.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            blended.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            NSError *blendError = nil;
            RedNaviMTLRenderPipelineState *bad = rn_render_pso_from_descriptor(nil, blended, NULL, &blendError);
            if ((bad && !bad->dead) || !blendError) { fprintf(stderr, "a fetch pipeline with fixed-function blending was not refused\n"); return 1; }
        }
        if (pso->n[1] != 1 || (pso->kind[1][0] & 0xff) != RN_AIR_COLOR_INPUT || pso->mi[1][0] != 0) { fprintf(stderr, "the pipeline's fragment metadata is not one colour input for colour 0\n"); return 1; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        RedNaviMTLTexture *tex = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:td];
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        if (!tex || !queue) { fprintf(stderr, "no texture or queue\n"); return 1; }
        const uint32_t green = 0xff00ff00, red = 0xffff0000, blue = 0xff0000ff;
        const struct { NSUInteger instances; uint32_t inside; const char *name; } cases[3] = {{1, red, "1 instance"}, {2, blue, "2 instances"}, {3, green, "3 instances"}};
        for (int c = 0; c < 3; c++)
            if (!metal_fetch_pass((id)queue, (id)pso, (id)tex, YES, cases[c].instances, cases[c].name) || !metal_fetch_read(cases[c].name, (id)tex, green, cases[c].inside)) return 1;
        if (!metal_fetch_pass((id)queue, (id)pso, (id)tex, YES, 2, "the clear pass") || !metal_fetch_pass((id)queue, (id)pso, (id)tex, NO, 1, "the load pass") ||
            !metal_fetch_read("load pass", (id)tex, green, green)) return 1;
        puts("metal-fetch: synthetic AIR vertex and fragment functions through the plug-in's pipeline builder, encoder, commit and texture readback give red/blue/green for 1/2/3 instances and green after a LOAD pass (SwiftShader CPU)");
        return 0;
    }
}

// 4x MSAA with [[sample_id]] and per-sample fetch, through the plug-in's pipeline builder, encoder, commit and resolve readback (SwiftShader CPU only; synthetic AIR from
// tests/host/metal_msaa_samples.ll, not Apple compiler output, no depth or stencil). The multisampled texture itself is never read back with a buffer copy: only the resolve target is.
static int metal_msaa_pass(id<MTLCommandQueue> q, id pso, id msaa, id resolve, BOOL clear, MTLStoreAction store, const char *what) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = msaa;
    rpd.colorAttachments[0].resolveTexture = resolve;
    rpd.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
    rpd.colorAttachments[0].storeAction = store;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { fprintf(stderr, "%s: no encoder\n", what); return 0; }
    [enc setRenderPipelineState:pso];
    [enc setScissorRect:(MTLScissorRect){1, 12, 2, 2}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s: command buffer status %ld: %s\n", what, (long)cb.status, cb.error.description.UTF8String ?: "-"); return 0; }
    return 1;
}

static int metal_msaa_main(const char *vertPath, const char *fragPath, const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        const char *gate = getenv("RN_MTL_FRAMEBUFFER_FETCH");
        if (!gate || !strcmp(gate, "0")) { fprintf(stderr, "unsupported: RN_MTL_FRAMEBUFFER_FETCH is not set\n"); return 2; }
        NSData *vertBits = [NSData dataWithContentsOfFile:@(vertPath)], *fragBits = [NSData dataWithContentsOfFile:@(fragPath)];
        if (!vertBits.length || !fragBits.length) { fprintf(stderr, "cannot read the bitcode files\n"); return 1; }
        rn_vk *vk = rn_vk_shared();
        if (!vk) { fprintf(stderr, "no device\n"); return 1; }
        if (!rn_vk_supports_sample_count(vk, 4)) { fprintf(stderr, "unsupported: no 4x sample count\n"); return 1; }
        if (!rn_vk_supports_sample_rate_shading(vk)) { fprintf(stderr, "unsupported: sampleRateShading is not enabled on the device\n"); return 1; }
        if (!rn_vk_supports_ordered_fetch(vk)) { fprintf(stderr, "unsupported: the device did not enable rasterization-order colour access\n"); return 1; }
        RedNaviMTLFunction *vert = [RedNaviMTLFunction new];
        vert->name = @"fetch_vertex"; vert->type = MTLFunctionTypeVertex; vert->bitcode = vertBits;
        id psos[2];
        const char *names[2] = {"sample_seed", "sample_rotate"};
        for (int i = 0; i < 2; i++) {
            RedNaviMTLFunction *frag = [RedNaviMTLFunction new];
            frag->name = @(names[i]); frag->type = MTLFunctionTypeFragment; frag->bitcode = fragBits;
            MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
            rd.vertexFunction = (id)vert;
            rd.fragmentFunction = (id)frag;
            rd.rasterSampleCount = 4;
            rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
            NSError *error = nil;
            RedNaviMTLRenderPipelineState *pso = rn_render_pso_from_descriptor(nil, rd, NULL, &error);
            if (!pso || pso->dead) { fprintf(stderr, "the plug-in's pipeline builder refused %s: %s\n", names[i], error.description.UTF8String ?: "dead pipeline"); return 1; }
            psos[i] = pso;
        }
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample;
        md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget;
        md.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *rdsc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        rdsc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rdsc.storageMode = MTLStorageModeShared;
        RedNaviMTLTexture *msaa = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:md];
        RedNaviMTLTexture *resolve = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:rdsc];
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        if (!msaa || !resolve || !queue) { fprintf(stderr, "no multisampled texture, resolve target or queue\n"); return 1; }
        const uint32_t green = 0xff00ff00, seeded = 0xff330099 /* red 51, green 0, blue 153 */, rotated = 0xff0000cc;
        if (!metal_msaa_pass((id)queue, psos[0], (id)msaa, (id)resolve, YES, MTLStoreActionStoreAndMultisampleResolve, "the seed pass") ||
            !metal_fetch_read("the resolved seed", (id)resolve, green, seeded)) return 1;
        if (!metal_msaa_pass((id)queue, psos[1], (id)msaa, (id)resolve, NO, MTLStoreActionMultisampleResolve, "the rotate pass") ||
            !metal_fetch_read("the resolved rotate", (id)resolve, green, rotated)) return 1;
        puts("metal-msaa: 4x samples, [[sample_id]] seed resolves to 51/0/153, per-sample fetch after a LOAD resolves to 0/0/204, outside green (SwiftShader CPU, synthetic AIR)");
        return 0;
    }
}

// Depth and stencil planes between buffers and a D32Float_Stencil8 texture through ordinary blit encoders (SwiftShader CPU only; run once with RN_MTL_GPU_BLITS=1 and once
// with 0). Direct aligned copies, an unaligned pitched stencil copy that must be repacked, and the refusals: both plane options, a depth plane of a stencil-only view, and raw copies
// of a multisampled texture in both directions. Neither the combined texture nor the multisampled one is read with getBytes:.
static MTLCommandBufferStatus depth_blit_cb(id<MTLCommandQueue> q, void (^body)(id<MTLBlitCommandEncoder>)) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    body(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status;
}

static int depth_blit_expect(const char *what, const uint8_t *bytes, size_t length, const uint8_t *want, const uint8_t *mask) {
    for (size_t i = 0; i < length; i++)
        if (bytes[i] != (mask[i] ? want[i] : 0xA5)) { fprintf(stderr, "%s: byte %zu is %02x, want %02x\n", what, i, bytes[i], mask[i] ? want[i] : 0xA5); return 0; }
    return 1;
}

static int depth_blit_main(const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:3 height:2 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        RedNaviMTLTexture *tex = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:td];
        if (!queue || !tex || !tex->img) { fprintf(stderr, "no D32Float_Stencil8 texture on this device (%s)\n", rn_vk_image_last_error()); return 1; }
        const MTLSize size = MTLSizeMake(3, 2, 1);
        const MTLOrigin zero = MTLOriginMake(0, 0, 0);
        const MTLBlitOption kDepth = MTLBlitOptionDepthFromDepthStencil, kStencil = MTLBlitOptionStencilFromDepthStencil;
        id<MTLCommandQueue> q = (id)queue;
        __block int ok = 1;
        RedNaviMTLBuffer * (^shared)(NSUInteger, uint8_t) = ^RedNaviMTLBuffer *(NSUInteger n, uint8_t fill) {
            RedNaviMTLBuffer *b = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:n options:MTLResourceStorageModeShared];
            if (b) memset(b.contents, fill, n);
            return b;
        };
        const float depth[6] = {0.125f, 0.25f, 0.5f, 0.75f, 1.0f, 0.0f};
        const uint8_t stencil[6] = {1, 17, 33, 49, 65, 81}, stencil2[6] = {2, 3, 5, 7, 11, 13};
        RedNaviMTLBuffer *dIn = shared(64, 0xEE), *sIn = shared(64, 0xEE), *s2In = shared(64, 0xEE);
        RedNaviMTLBuffer *dOut = shared(64, 0xA5), *sOut = shared(64, 0xA5), *s2Out = shared(64, 0xA5), *dOut2 = shared(64, 0xA5);
        if (!dIn || !sIn || !s2In || !dOut || !sOut || !s2Out || !dOut2) { fprintf(stderr, "no buffers\n"); return 1; }
        for (int r = 0; r < 2; r++) memcpy((uint8_t *)dIn.contents + 4 + r * 16, depth + r * 3, 12);             // offset 4, 16-byte rows
        for (int r = 0; r < 2; r++) memcpy((uint8_t *)sIn.contents + 4 + r * 8, stencil + r * 3, 3);             // offset 4, 8-byte rows
        for (int r = 0; r < 2; r++) memcpy((uint8_t *)s2In.contents + 1 + r * 5, stencil2 + r * 3, 3);           // offset 1, 5-byte rows (not 4-aligned)
        void (^upload)(id<MTLBlitCommandEncoder>, RedNaviMTLBuffer *, NSUInteger, NSUInteger, MTLBlitOption) =
            ^(id<MTLBlitCommandEncoder> e, RedNaviMTLBuffer *b, NSUInteger off, NSUInteger bpr, MTLBlitOption o) {
                [e copyFromBuffer:(id)b sourceOffset:off sourceBytesPerRow:bpr sourceBytesPerImage:bpr * 2 sourceSize:size toTexture:(id)tex destinationSlice:0 destinationLevel:0 destinationOrigin:zero options:o];
            };
        void (^download)(id<MTLBlitCommandEncoder>, RedNaviMTLBuffer *, NSUInteger, NSUInteger, MTLBlitOption) =
            ^(id<MTLBlitCommandEncoder> e, RedNaviMTLBuffer *b, NSUInteger off, NSUInteger bpr, MTLBlitOption o) {
                [e copyFromTexture:(id)tex sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)b destinationOffset:off destinationBytesPerRow:bpr destinationBytesPerImage:bpr * 2 options:o];
            };
        // expected readbacks (bytes of the destination buffer, mask 1 where data is expected, 0 where the 0xA5 guard must remain)
        uint8_t wantD[64], maskD[64], wantS[64], maskS[64], wantS2[64], maskS2[64];
        memset(maskD, 0, 64); memset(maskS, 0, 64); memset(maskS2, 0, 64); memset(wantD, 0, 64); memset(wantS, 0, 64); memset(wantS2, 0, 64);
        for (int r = 0; r < 2; r++) { memcpy(wantD + 4 + r * 16, depth + r * 3, 12); memset(maskD + 4 + r * 16, 1, 12); memcpy(wantS + 4 + r * 8, stencil + r * 3, 3); memset(maskS + 4 + r * 8, 1, 3);
                                      memcpy(wantS2 + 1 + r * 5, stencil2 + r * 3, 3); memset(maskS2 + 1 + r * 5, 1, 3); }
        const MTLBlitOption kBoth = kDepth | kStencil;
        // refusals first, then the same valid copies afterwards
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:2 height:2 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
        RedNaviMTLTexture *msaa = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:md];
        id<MTLTexture> stencilView = [(id<MTLTexture>)tex newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        RedNaviMTLBuffer *guard1 = shared(64, 0xA5), *guard2 = shared(64, 0xA5);
        if (!msaa || !stencilView || !guard1 || !guard2) { fprintf(stderr, "no multisampled texture or stencil view\n"); return 1; }
        const MTLSize two = MTLSizeMake(2, 2, 1);
        {   // no raw host mirror is ever made for a combined or a multisampled image, even a lazy private one
            rn_vk *shared = rn_vk_shared();
            if (rn_vk_image_ensure_staging(shared, tex->img) || rn_vk_image_ensure_staging(shared, msaa->img)) { fprintf(stderr, "a raw host mirror was allowed for a combined or multisampled image\n"); return 1; }
        }
        void (^refused)(const char *, void (^)(id<MTLBlitCommandEncoder>)) = ^(const char *what, void (^body)(id<MTLBlitCommandEncoder>)) {
            if (depth_blit_cb(q, body) != MTLCommandBufferStatusError) { fprintf(stderr, "%s: was not refused\n", what); ok = 0; }
        };
        refused("both plane options", ^(id<MTLBlitCommandEncoder> e) { download(e, dOut2, 0, 16, kBoth); });
        refused("a depth plane of a stencil-only view", ^(id<MTLBlitCommandEncoder> e) {
            [e copyFromTexture:stencilView sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)guard1 destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:32 options:kDepth]; });
        refused("a multisampled texture to a buffer", ^(id<MTLBlitCommandEncoder> e) {
            [e copyFromTexture:(id)msaa sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:two toBuffer:(id)guard1 destinationOffset:0 destinationBytesPerRow:8 destinationBytesPerImage:16 options:MTLBlitOptionNone]; });
        refused("a buffer to a multisampled texture", ^(id<MTLBlitCommandEncoder> e) {
            [e copyFromBuffer:(id)guard2 sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:16 sourceSize:two toTexture:(id)msaa destinationSlice:0 destinationLevel:0 destinationOrigin:zero options:MTLBlitOptionNone]; });
        refused("a combined texture without a plane option", ^(id<MTLBlitCommandEncoder> e) { download(e, guard2, 0, 16, MTLBlitOptionNone); });
        const uint8_t sentinel = 0xA5;
        for (int i = 0; i < 64; i++) if (((uint8_t *)dOut2.contents)[i] != sentinel || ((uint8_t *)guard1.contents)[i] != sentinel || ((uint8_t *)guard2.contents)[i] != sentinel) { fprintf(stderr, "a refused copy wrote to its buffer\n"); ok = 0; break; }
        // valid: depth and stencil uploads and readbacks (direct), then an unaligned pitched stencil update repacked
        if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) { upload(e, dIn, 4, 16, kDepth); upload(e, sIn, 4, 8, kStencil); }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the aligned uploads failed\n"); ok = 0; }
        if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) { download(e, dOut, 4, 16, kDepth); download(e, sOut, 4, 8, kStencil); }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the aligned readbacks failed\n"); ok = 0; }
        ok = ok && depth_blit_expect("depth readback", dOut.contents, 64, wantD, maskD) && depth_blit_expect("stencil readback", sOut.contents, 64, wantS, maskS);
        if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) { upload(e, s2In, 1, 5, kStencil); }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the unaligned stencil upload failed\n"); ok = 0; }
        memset(dOut.contents, 0xA5, 64);
        if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) { download(e, s2Out, 1, 5, kStencil); download(e, dOut, 4, 16, kDepth); }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the final readbacks failed\n"); ok = 0; }
        ok = ok && depth_blit_expect("updated stencil", s2Out.contents, 64, wantS2, maskS2) && depth_blit_expect("depth after the stencil update (bit-exact)", dOut.contents, 64, wantD, maskD);
        {   // texture to texture: a whole-format D32Float_Stencil8 rectangle copies both planes, a stencil-only view copies only the stencil plane, invalid copies write nothing
            MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:4 height:3 mipmapped:NO];
            cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            cd.storageMode = MTLStorageModePrivate;
            RedNaviMTLTexture *src = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:cd], *dst = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:cd];
            MTLTextureDescriptor *ms = [cd copy];
            ms.textureType = MTLTextureType2DMultisample; ms.sampleCount = 4; ms.usage = MTLTextureUsageRenderTarget;
            RedNaviMTLTexture *ms4 = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:ms];
            id<MTLTexture> srcStencil = src ? [(id<MTLTexture>)src newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8] : nil;
            id<MTLTexture> dstStencil = dst ? [(id<MTLTexture>)dst newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8] : nil;
            if (!src || !dst || !ms4 || !srcStencil || !dstStencil) { fprintf(stderr, "no D32S8 textures or stencil views for the texture copies (%s)\n", rn_vk_image_last_error()); return 1; }
            float sd[12], dd[12], wantD[12];
            uint8_t ss[12], ds[12], wantS[12];
            for (int i = 0; i < 12; i++) { sd[i] = 0.01f * (i + 1); ss[i] = (uint8_t)(10 + i); dd[i] = 0.5f + 0.01f * i; ds[i] = (uint8_t)(100 + i); }
            const MTLSize whole = MTLSizeMake(4, 3, 1);
            void (^seed)(RedNaviMTLTexture *, const float *, const uint8_t *) = ^(RedNaviMTLTexture *t, const float *d, const uint8_t *st) {
                RedNaviMTLBuffer *bd = shared(64, 0), *bs = shared(64, 0);
                memcpy(bd.contents, d, 48); memcpy(bs.contents, st, 12);
                if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                        [e copyFromBuffer:(id)bd sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:48 sourceSize:whole toTexture:(id)t destinationSlice:0 destinationLevel:0 destinationOrigin:zero options:kDepth];
                        [e copyFromBuffer:(id)bs sourceOffset:0 sourceBytesPerRow:4 sourceBytesPerImage:12 sourceSize:whole toTexture:(id)t destinationSlice:0 destinationLevel:0 destinationOrigin:zero options:kStencil];
                    }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "seeding a D32S8 texture failed\n"); ok = 0; }
            };
            int (^check)(const char *, RedNaviMTLTexture *, const float *, const uint8_t *) = ^int(const char *what, RedNaviMTLTexture *t, const float *d, const uint8_t *st) {
                RedNaviMTLBuffer *bd = shared(64, 0xA5), *bs = shared(64, 0xA5);
                if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                        [e copyFromTexture:(id)t sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:whole toBuffer:(id)bd destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:48 options:kDepth];
                        [e copyFromTexture:(id)t sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:whole toBuffer:(id)bs destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:12 options:kStencil];
                    }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s: the readback failed\n", what); return 0; }
                for (int i = 0; i < 12; i++) {
                    if (memcmp((float *)bd.contents + i, &d[i], 4) || ((uint8_t *)bs.contents)[i] != st[i]) {
                        fprintf(stderr, "%s: texel %d is depth %g stencil %u, want %g and %u\n", what, i, ((float *)bd.contents)[i], ((uint8_t *)bs.contents)[i], d[i], st[i]);
                        return 0;
                    }
                }
                return 1;
            };
            seed(src, sd, ss); seed(dst, dd, ds);
            // whole format: source (1..2, 0..1) to destination (1..2, 1..2), both planes
            memcpy(wantD, dd, sizeof(wantD)); memcpy(wantS, ds, sizeof(wantS));
            for (int y = 0; y < 2; y++) for (int x = 0; x < 2; x++) { wantD[(y + 1) * 4 + 1 + x] = sd[y * 4 + 1 + x]; wantS[(y + 1) * 4 + 1 + x] = ss[y * 4 + 1 + x]; }
            if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                    [e copyFromTexture:(id)src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1, 0, 0) sourceSize:MTLSizeMake(2, 2, 1) toTexture:(id)dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(1, 1, 0)];
                }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the D32S8 rectangle copy failed\n"); ok = 0; }
            else ok = ok && check("D32S8 rectangle (both planes)", dst, wantD, wantS);
            // stencil-only views: source (0..1, 1) to destination (2..3, 2), the stencil plane alone
            for (int x = 0; x < 2; x++) wantS[2 * 4 + 2 + x] = ss[1 * 4 + x];
            if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                    [e copyFromTexture:srcStencil sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 1, 0) sourceSize:MTLSizeMake(2, 1, 1) toTexture:dstStencil destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2, 2, 0)];
                }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the stencil-view rectangle copy failed\n"); ok = 0; }
            else ok = ok && check("stencil-only views (stencil plane only)", dst, wantD, wantS);
            // invalid copies write nothing: a combined texture to a stencil-only view, another sample count, a rectangle outside the texture
            void (^refusedCopy)(const char *, id<MTLTexture>, id<MTLTexture>, MTLSize) = ^(const char *what, id<MTLTexture> from, id<MTLTexture> to, MTLSize sz) {
                if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                        [e copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:sz toTexture:to destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
                    }) != MTLCommandBufferStatusError) { fprintf(stderr, "%s: was not refused\n", what); ok = 0; }
            };
            refusedCopy("a combined texture to a stencil-only view", (id)src, dstStencil, MTLSizeMake(2, 2, 1));
            refusedCopy("a sample count mismatch", (id)src, (id)ms4, MTLSizeMake(2, 2, 1));
            refusedCopy("a rectangle outside the texture", (id)src, (id)dst, MTLSizeMake(5, 1, 1));
            ok = ok && check("after the refused copies", dst, wantD, wantS);
            wantS[0] = ss[11];
            if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                    [e copyFromTexture:srcStencil sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3, 2, 0) sourceSize:MTLSizeMake(1, 1, 1) toTexture:dstStencil destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the stencil copy after the refusals failed\n"); ok = 0; }
            else ok = ok && check("a valid stencil copy after the refusals", dst, wantD, wantS);
            {   // an empty buffer copy is a no-op only when its options are valid: the plane rules apply to a zero extent too, and the guard buffer is never written
                RedNaviMTLBuffer *guardBuf = shared(64, 0xA5);
                const MTLSize empty = MTLSizeMake(0, 0, 0);
                void (^emptyCopy)(const char *, id<MTLTexture>, MTLBlitOption, MTLCommandBufferStatus) = ^(const char *what, id<MTLTexture> from, MTLBlitOption o, MTLCommandBufferStatus want) {
                    if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                            [e copyFromTexture:from sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:empty toBuffer:(id)guardBuf destinationOffset:0 destinationBytesPerRow:16 destinationBytesPerImage:16 options:o];
                        }) != want) { fprintf(stderr, "%s: empty copy had the wrong outcome\n", what); ok = 0; }
                };
                emptyCopy("empty, combined, no plane", (id)src, MTLBlitOptionNone, MTLCommandBufferStatusError);
                emptyCopy("empty, stencil-only view, depth option", srcStencil, kDepth, MTLCommandBufferStatusError);
                emptyCopy("empty, multisampled, valid option", (id)ms4, kStencil, MTLCommandBufferStatusError);
                emptyCopy("empty, combined, depth plane", (id)src, kDepth, MTLCommandBufferStatusCompleted);
                emptyCopy("empty, stencil-only view, stencil option", srcStencil, kStencil, MTLCommandBufferStatusCompleted);
                for (int i = 0; i < 64; i++) if (((uint8_t *)guardBuf.contents)[i] != 0xA5) { fprintf(stderr, "an empty copy wrote to its buffer\n"); ok = 0; break; }
            }
        }
        if (ok) puts("depth-blit: depth and stencil planes copy exactly (aligned direct, unaligned pitched stencil repacked), guards and padding untouched, five invalid copies refused and later copies still work; texture to texture: a D32S8 rectangle copies both planes, stencil-only views copy only stencil, three invalid copies write nothing, empty buffer copies obey the plane rules");
        return ok ? 0 : 1;
    }
}

// Split depth/stencil attachments (separate D32Float and Stencil8 arrays) loaded and stored through every layer, a deferred store action, the refusals of what cannot be honoured,
// and a sample-zero resolve of both planes of a 4x D32Float_Stencil8 into a single-sample one (SwiftShader CPU only). The textures are read only through aspect blits.
static MTLCommandBufferStatus depth_pass_cb(id<MTLCommandQueue> q, MTLRenderPassDescriptor *rpd, void (^body)(id<MTLRenderCommandEncoder>)) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!e) return MTLCommandBufferStatusError;                    // refused when the encoder was made
    if (body) body(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status;
}

static RedNaviMTLTexture *depth_pass_texture(MTLPixelFormat pf, MTLTextureType type, NSUInteger slices, NSUInteger samples) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.pixelFormat = pf; td.textureType = type; td.width = 3; td.height = 2; td.depth = 1; td.arrayLength = slices; td.sampleCount = samples;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
    return [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:td];
}

static int depth_pass_main(const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        id<MTLCommandQueue> q = (id)queue;
        RedNaviMTLTexture *dTex = depth_pass_texture(MTLPixelFormatDepth32Float, MTLTextureType2DArray, 2, 1);
        RedNaviMTLTexture *sTex = depth_pass_texture(MTLPixelFormatStencil8, MTLTextureType2DArray, 2, 1);
        if (!queue || !dTex || !sTex) { fprintf(stderr, "no split depth or stencil array (%s)\n", rn_vk_image_last_error()); return 1; }
        __block int ok = 1;
        const MTLSize size = MTLSizeMake(3, 2, 1);
        const MTLOrigin zero = MTLOriginMake(0, 0, 0);
        const float depth[2][6] = {{0.125f, 0.25f, 0.5f, 0.75f, 1.0f, 0.0f}, {0.0625f, 0.1875f, 0.3125f, 0.4375f, 0.5625f, 0.6875f}};
        const uint8_t stencil[2][6] = {{1, 17, 33, 49, 65, 81}, {2, 3, 5, 7, 11, 13}};
        RedNaviMTLBuffer *(^shared)(NSUInteger, uint8_t) = ^RedNaviMTLBuffer *(NSUInteger n, uint8_t fill) {
            RedNaviMTLBuffer *b = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:n options:MTLResourceStorageModeShared];
            if (b) memset(b.contents, fill, n);
            return b;
        };
        // seed each layer with its own values through ordinary blits
        RedNaviMTLBuffer *seedD = shared(64, 0), *seedS = shared(64, 0);
        memcpy(seedD.contents, depth[0], 24); memcpy((uint8_t *)seedD.contents + 32, depth[1], 24);
        memcpy(seedS.contents, stencil[0], 6); memcpy((uint8_t *)seedS.contents + 8, stencil[1], 6);
        if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                for (NSUInteger layer = 0; layer < 2; layer++) {
                    [e copyFromBuffer:(id)seedD sourceOffset:layer * 32 sourceBytesPerRow:12 sourceBytesPerImage:24 sourceSize:size toTexture:(id)dTex destinationSlice:layer destinationLevel:0 destinationOrigin:zero options:MTLBlitOptionNone];
                    [e copyFromBuffer:(id)seedS sourceOffset:layer * 8 sourceBytesPerRow:3 sourceBytesPerImage:6 sourceSize:size toTexture:(id)sTex destinationSlice:layer destinationLevel:0 destinationOrigin:zero options:MTLBlitOptionNone];
                }
            }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "seeding the layers failed\n"); return 1; }
        int (^verify)(const char *, const float (*)[6], const uint8_t (*)[6]) = ^int(const char *what, const float (*wantD)[6], const uint8_t (*wantS)[6]) {
            RedNaviMTLBuffer *outD = shared(64, 0xA5), *outS = shared(64, 0xA5);
            if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                    for (NSUInteger layer = 0; layer < 2; layer++) {
                        [e copyFromTexture:(id)dTex sourceSlice:layer sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)outD destinationOffset:layer * 32 destinationBytesPerRow:12 destinationBytesPerImage:24 options:MTLBlitOptionNone];
                        [e copyFromTexture:(id)sTex sourceSlice:layer sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)outS destinationOffset:layer * 8 destinationBytesPerRow:3 destinationBytesPerImage:6 options:MTLBlitOptionNone];
                    }
                }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s: the readback failed\n", what); return 0; }
            for (int layer = 0; layer < 2; layer++) {
                const float *gd = (const float *)((uint8_t *)outD.contents + layer * 32);
                const uint8_t *gs = (const uint8_t *)outS.contents + layer * 8;
                for (int i = 0; i < 6; i++) {
                    if (memcmp(&gd[i], &wantD[layer][i], 4)) { fprintf(stderr, "%s: depth layer %d texel %d is %g, want %g\n", what, layer, i, gd[i], wantD[layer][i]); return 0; }
                    if (gs[i] != wantS[layer][i]) { fprintf(stderr, "%s: stencil layer %d texel %d is %u, want %u\n", what, layer, i, gs[i], wantS[layer][i]); return 0; }
                }
                for (int i = 24; i < 32; i++) if (((uint8_t *)outD.contents)[layer * 32 + i - 24 + 24] != 0xA5) { fprintf(stderr, "%s: depth padding written\n", what); return 0; }
                if (gs[6] != 0xA5 || gs[7] != 0xA5) { fprintf(stderr, "%s: stencil padding written\n", what); return 0; }
            }
            return 1;
        };
        ok = verify("seed", depth, stencil);
        // LOAD + STORE on every layer: layer 1 must come back as it was (a missed copy of layer 1 would zero it)
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.depthAttachment.texture = (id)dTex; rpd.depthAttachment.loadAction = MTLLoadActionLoad; rpd.depthAttachment.storeAction = MTLStoreActionStore;
        rpd.stencilAttachment.texture = (id)sTex; rpd.stencilAttachment.loadAction = MTLLoadActionLoad; rpd.stencilAttachment.storeAction = MTLStoreActionStore;
        rpd.renderTargetArrayLength = 2;
        if (depth_pass_cb(q, rpd, nil) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the LOAD+STORE split pass failed\n"); ok = 0; }
        else ok = ok && verify("LOAD+STORE", depth, stencil);
        // depth CLEAR 0.75 with a store action set only when the encoder runs, stencil LOAD: depth is 0.75 in both layers, stencil still distinct per layer
        rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.depthAttachment.texture = (id)dTex; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 0.75; rpd.depthAttachment.storeAction = MTLStoreActionUnknown;
        rpd.stencilAttachment.texture = (id)sTex; rpd.stencilAttachment.loadAction = MTLLoadActionLoad; rpd.stencilAttachment.storeAction = MTLStoreActionStore;
        rpd.renderTargetArrayLength = 2;
        float cleared[2][6];
        for (int l = 0; l < 2; l++) for (int i = 0; i < 6; i++) cleared[l][i] = 0.75f;
        if (depth_pass_cb(q, rpd, ^(id<MTLRenderCommandEncoder> e) { [e setDepthStoreAction:MTLStoreActionStore]; }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the clear pass with a deferred store failed\n"); ok = 0; }
        else ok = ok && verify("CLEAR+deferred store", cleared, stencil);
        // a LOAD that matters: stencil CLEAR 91 with depth LOAD+STORE (depth must keep its 0.75, stencil must change on both layers). A pass without draws cannot prove a plane's LOAD by itself;
        // the clear of the other plane and the readback of both is what is claimed here.
        rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.depthAttachment.texture = (id)dTex; rpd.depthAttachment.loadAction = MTLLoadActionLoad; rpd.depthAttachment.storeAction = MTLStoreActionStore;
        rpd.stencilAttachment.texture = (id)sTex; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.clearStencil = 91; rpd.stencilAttachment.storeAction = MTLStoreActionStore;
        rpd.renderTargetArrayLength = 2;
        uint8_t cleared91[2][6];
        memset(cleared91, 91, sizeof(cleared91));
        if (depth_pass_cb(q, rpd, nil) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the stencil clear pass with a depth load failed\n"); ok = 0; }
        else ok = ok && verify("stencil CLEAR 91, depth LOAD", cleared, cleared91);
        // refusals, none of which may reach render submission: split 4x with a store, custom sample positions, an unknown final store action, an unsupported resolve filter
        RedNaviMTLTexture *dMs = depth_pass_texture(MTLPixelFormatDepth32Float, MTLTextureType2DMultisample, 1, 4);
        RedNaviMTLTexture *sMs = depth_pass_texture(MTLPixelFormatStencil8, MTLTextureType2DMultisample, 1, 4);
        RedNaviMTLTexture *cMs = depth_pass_texture(MTLPixelFormatDepth32Float_Stencil8, MTLTextureType2DMultisample, 1, 4);
        RedNaviMTLTexture *cOne = depth_pass_texture(MTLPixelFormatDepth32Float_Stencil8, MTLTextureType2D, 1, 1);
        if (!dMs || !sMs || !cMs || !cOne) { fprintf(stderr, "no multisampled depth or stencil textures (%s)\n", rn_vk_image_last_error()); return 1; }
        void (^refused)(const char *, MTLRenderPassDescriptor *, void (^)(id<MTLRenderCommandEncoder>)) = ^(const char *what, MTLRenderPassDescriptor *d, void (^body)(id<MTLRenderCommandEncoder>)) {
            if (depth_pass_cb(q, d, body) != MTLCommandBufferStatusError) { fprintf(stderr, "%s: was not refused\n", what); ok = 0; }
        };
        MTLRenderPassDescriptor *(^combinedPass)(MTLStoreAction, MTLStoreAction) = ^MTLRenderPassDescriptor *(MTLStoreAction ds, MTLStoreAction ss) {
            MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
            d.depthAttachment.texture = (id)cMs; d.depthAttachment.loadAction = MTLLoadActionClear; d.depthAttachment.clearDepth = 0.5; d.depthAttachment.storeAction = ds;
            d.stencilAttachment.texture = (id)cMs; d.stencilAttachment.loadAction = MTLLoadActionClear; d.stencilAttachment.clearStencil = 37; d.stencilAttachment.storeAction = ss;
            return d;
        };
        MTLRenderPassDescriptor *splitMs = [MTLRenderPassDescriptor renderPassDescriptor];
        splitMs.depthAttachment.texture = (id)dMs; splitMs.depthAttachment.loadAction = MTLLoadActionClear; splitMs.depthAttachment.storeAction = MTLStoreActionStore;
        splitMs.stencilAttachment.texture = (id)sMs; splitMs.stencilAttachment.loadAction = MTLLoadActionClear; splitMs.stencilAttachment.storeAction = MTLStoreActionStore;
        refused("a split 4x pass that stores", splitMs, nil);
        refused("custom sample positions", combinedPass(MTLStoreActionStore, MTLStoreActionStore), ^(id<MTLRenderCommandEncoder> e) { [e setDepthStoreActionOptions:MTLStoreActionOptionCustomSamplePositions]; });
        refused("an unknown final store action", combinedPass(MTLStoreActionUnknown, MTLStoreActionStore), nil);
        refused("a resolve without a resolve texture", combinedPass(MTLStoreActionMultisampleResolve, MTLStoreActionMultisampleResolve), nil);
        MTLRenderPassDescriptor *coupled = combinedPass(MTLStoreActionMultisampleResolve, MTLStoreActionMultisampleResolve);
        coupled.depthAttachment.resolveTexture = (id)cOne; coupled.stencilAttachment.resolveTexture = (id)cOne;
        coupled.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterMax; coupled.stencilAttachment.stencilResolveFilter = MTLMultisampleStencilResolveFilterDepthResolvedSample;
        refused("a stencil filter coupled to a max depth resolve", coupled, nil);
        // the positive: both planes resolved by sample 0 into one single-sample texture, read back by aspect blits
        MTLRenderPassDescriptor *resolve = combinedPass(MTLStoreActionMultisampleResolve, MTLStoreActionMultisampleResolve);
        resolve.depthAttachment.resolveTexture = (id)cOne; resolve.stencilAttachment.resolveTexture = (id)cOne;
        if (!rn_vk_supports_depth_stencil_resolve(rn_vk_shared())) {
            fprintf(stderr, "unsupported: this device has no depth/stencil resolve; the refusals above passed, the positive resolve cannot\n");
            return 1;
        }
        if (depth_pass_cb(q, resolve, nil) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the sample-zero depth/stencil resolve failed\n"); ok = 0; }
        else {
            RedNaviMTLBuffer *rd = shared(64, 0xA5), *rs = shared(64, 0xA5);
            if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                    [e copyFromTexture:(id)cOne sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)rd destinationOffset:0 destinationBytesPerRow:12 destinationBytesPerImage:24 options:MTLBlitOptionDepthFromDepthStencil];
                    [e copyFromTexture:(id)cOne sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)rs destinationOffset:0 destinationBytesPerRow:3 destinationBytesPerImage:6 options:MTLBlitOptionStencilFromDepthStencil];
                }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "reading the resolved texture failed\n"); ok = 0; }
            else for (int i = 0; i < 6; i++) {
                if (((float *)rd.contents)[i] != 0.5f || ((uint8_t *)rs.contents)[i] != 37) { fprintf(stderr, "resolved texel %d: depth %g stencil %u, want 0.5 and 37\n", i, ((float *)rd.contents)[i], ((uint8_t *)rs.contents)[i]); ok = 0; break; }
            }
        }
        // the final store actions, through the production encoders (the command buffers are inspected before they are committed)
        RedNaviMTLTexture *colorTex = depth_pass_texture(MTLPixelFormatBGRA8Unorm, MTLTextureType2D, 1, 1);
        if (!colorTex) { fprintf(stderr, "no colour texture\n"); return 1; }
        NSUInteger (^passesIn)(id<MTLCommandBuffer>) = ^NSUInteger(id<MTLCommandBuffer> cb) {
            NSUInteger n = 0;
            for (id r in ((RedNaviMTLCommandBuffer *)cb)->records) if ([r isKindOfClass:[RNRenderPass class]]) n++;
            return n;
        };
        MTLRenderPassDescriptor *(^colorPass)(MTLStoreAction) = ^MTLRenderPassDescriptor *(MTLStoreAction a) {
            MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
            d.colorAttachments[0].texture = (id)colorTex; d.colorAttachments[0].loadAction = MTLLoadActionClear; d.colorAttachments[0].storeAction = a;
            return d;
        };
        MTLRenderPassDescriptor *customArray = [MTLRenderPassDescriptor renderPassDescriptor];
        customArray.colorAttachments[0].texture = (id)colorTex; customArray.colorAttachments[0].loadAction = MTLLoadActionClear; customArray.colorAttachments[0].storeAction = MTLStoreActionStore;
        if ([customArray respondsToSelector:@selector(setSamplePositions:count:)]) {
            const MTLSamplePosition positions[4] = {{0.25f, 0.25f}, {0.75f, 0.25f}, {0.25f, 0.75f}, {0.75f, 0.75f}};
            [customArray setSamplePositions:positions count:4];
            refused("a custom sample position array without store options", customArray, nil);
        } else { fprintf(stderr, "this SDK has no setSamplePositions:count:\n"); ok = 0; }
        MTLRenderPassDescriptor *optionPass = colorPass(MTLStoreActionStore);
        optionPass.colorAttachments[0].storeActionOptions = MTLStoreActionOptionCustomSamplePositions;
        refused("a colour store option in the descriptor only", optionPass, nil);
        if (depth_pass_cb(q, optionPass, ^(id<MTLRenderCommandEncoder> e) { [e setColorStoreActionOptions:MTLStoreActionOptionNone atIndex:0]; }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "a colour store option set back to None was still refused\n"); ok = 0; }
        refused("an unknown colour store action", colorPass(MTLStoreActionUnknown), nil);
        refused("a deferred colour resolve without a resolve texture", colorPass(MTLStoreActionStore), ^(id<MTLRenderCommandEncoder> e) { [e setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0]; });
        {   // parallel parents: a deferred store action on the parent is honoured and the pass is recorded once; still unknown at the end, the command buffer fails and nothing is recorded
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLParallelRenderCommandEncoder> parent = [cb parallelRenderCommandEncoderWithDescriptor:colorPass(MTLStoreActionUnknown)];
            [parent setColorStoreAction:MTLStoreActionStore atIndex:0];
            [[parent renderCommandEncoder] endEncoding];
            [parent endEncoding];
            if (passesIn(cb) != 1) { fprintf(stderr, "a parallel pass with a deferred colour store recorded %lu passes\n", (unsigned long)passesIn(cb)); ok = 0; }
            [cb commit]; [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "a parallel pass with a deferred colour store did not complete\n"); ok = 0; }
            cb = [q commandBuffer];
            parent = [cb parallelRenderCommandEncoderWithDescriptor:colorPass(MTLStoreActionUnknown)];
            [[parent renderCommandEncoder] endEncoding];
            [parent endEncoding];
            if (passesIn(cb) != 0) { fprintf(stderr, "a parallel pass with an unknown colour store was recorded\n"); ok = 0; }
            [cb commit]; [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusError) { fprintf(stderr, "a parallel pass with an unknown colour store did not fail\n"); ok = 0; }
            cb = [q commandBuffer];
            MTLRenderPassDescriptor *depthParallel = combinedPass(MTLStoreActionUnknown, MTLStoreActionStore);
            parent = [cb parallelRenderCommandEncoderWithDescriptor:depthParallel];
            [parent setDepthStoreAction:MTLStoreActionStore];
            [[parent renderCommandEncoder] endEncoding];
            [parent endEncoding];
            if (passesIn(cb) != 1) { fprintf(stderr, "a parallel pass with a deferred depth store recorded %lu passes\n", (unsigned long)passesIn(cb)); ok = 0; }
            [cb commit]; [cb waitUntilCompleted];
        }
        // one plane of a combined format resolved by itself (needs the device's independent resolve rules); a device without them must refuse these and leave 0.5/37
        void (^checkResolved)(const char *, float, uint8_t) = ^(const char *what, float wantD, uint8_t wantS) {
            RedNaviMTLBuffer *rd = shared(64, 0xA5), *rs = shared(64, 0xA5);
            if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                    [e copyFromTexture:(id)cOne sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)rd destinationOffset:0 destinationBytesPerRow:12 destinationBytesPerImage:24 options:MTLBlitOptionDepthFromDepthStencil];
                    [e copyFromTexture:(id)cOne sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:size toBuffer:(id)rs destinationOffset:0 destinationBytesPerRow:3 destinationBytesPerImage:6 options:MTLBlitOptionStencilFromDepthStencil];
                }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s: reading the resolved texture failed\n", what); ok = 0; return; }
            for (int i = 0; i < 6; i++)
                if (((float *)rd.contents)[i] != wantD || ((uint8_t *)rs.contents)[i] != wantS) { fprintf(stderr, "%s: texel %d is depth %g stencil %u, want %g and %u\n", what, i, ((float *)rd.contents)[i], ((uint8_t *)rs.contents)[i], wantD, wantS); ok = 0; return; }
        };
        const BOOL independent = rn_vk_supports_independent_resolve_none(rn_vk_shared());
        MTLRenderPassDescriptor *depthOnlyResolve = combinedPass(MTLStoreActionMultisampleResolve, MTLStoreActionStore);
        depthOnlyResolve.depthAttachment.clearDepth = 0.25; depthOnlyResolve.stencilAttachment.clearStencil = 97;
        depthOnlyResolve.depthAttachment.resolveTexture = (id)cOne;
        MTLRenderPassDescriptor *stencilOnlyResolve = combinedPass(MTLStoreActionStore, MTLStoreActionMultisampleResolve);
        stencilOnlyResolve.depthAttachment.clearDepth = 0.75; stencilOnlyResolve.stencilAttachment.clearStencil = 63;
        stencilOnlyResolve.stencilAttachment.resolveTexture = (id)cOne;
        if (independent) {
            if (depth_pass_cb(q, depthOnlyResolve, nil) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the depth-only resolve failed\n"); ok = 0; }
            else checkResolved("depth-only resolve", 0.25f, 37);
            if (depth_pass_cb(q, stencilOnlyResolve, nil) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the stencil-only resolve failed\n"); ok = 0; }
            else checkResolved("stencil-only resolve", 0.25f, 63);
        } else {
            refused("a depth-only resolve without independent resolve", depthOnlyResolve, nil);
            refused("a stencil-only resolve without independent resolve", stencilOnlyResolve, nil);
            checkResolved("after the refused single-plane resolves", 0.5f, 37);
        }
        {   // 4x to 4x image copy: a uniform clear stored in one multisampled texture, copied whole to another, then loaded and resolved there (a uniform clear only shows that the copy
            // keeps the samples, not that each sample survives separately)
            RedNaviMTLTexture *cMs2 = depth_pass_texture(MTLPixelFormatDepth32Float_Stencil8, MTLTextureType2DMultisample, 1, 4);
            if (!cMs2) { fprintf(stderr, "no second multisampled texture\n"); return 1; }
            MTLRenderPassDescriptor *fill = combinedPass(MTLStoreActionStore, MTLStoreActionStore);
            fill.depthAttachment.clearDepth = 0.375; fill.stencilAttachment.clearStencil = 53;
            if (depth_pass_cb(q, fill, nil) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "filling the 4x source failed\n"); ok = 0; }
            else if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) { [e copyFromTexture:(id)cMs toTexture:(id)cMs2]; }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the 4x to 4x image copy failed\n"); ok = 0; }
            else {
                MTLRenderPassDescriptor *load = [MTLRenderPassDescriptor renderPassDescriptor];
                load.depthAttachment.texture = (id)cMs2; load.depthAttachment.loadAction = MTLLoadActionLoad; load.depthAttachment.storeAction = MTLStoreActionMultisampleResolve; load.depthAttachment.resolveTexture = (id)cOne;
                load.stencilAttachment.texture = (id)cMs2; load.stencilAttachment.loadAction = MTLLoadActionLoad; load.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve; load.stencilAttachment.resolveTexture = (id)cOne;
                if (depth_pass_cb(q, load, nil) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "loading and resolving the copied 4x texture failed\n"); ok = 0; }
                else checkResolved("4x to 4x copy, loaded and resolved", 0.375f, 53);
            }
        }
        fprintf(stderr, "depth-pass: single-plane resolves %s on this device\n", independent ? "ran (independent resolve)" : "were refused (no independent resolve)");
        if (ok) puts("depth-pass: split layers load and store exactly (clear and deferred store too), five invalid configurations refused before render submission, sample-zero resolve of both planes exact (an all-equal clear: no claim about min or max)");
        return ok ? 0 : 1;
    }
}

// Dispatch geometry through a real compute encoder (synthetic AIR in
// tests/host/metal_compute_grid.ll), including GPU-produced indirect counts.
static MTLCommandBufferStatus compute_grid_cb(id<MTLCommandQueue> q, void (^body)(id<MTLComputeCommandEncoder>)) {
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    body(e);
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    return cb.status;
}

static BOOL offscreen_test_radv_dir(const char *dir) {
    const char *env = getenv("RN_VK_DIR");
    rn_vk_probe_info info;
    char error[256] = "";
    if (env && strcmp(env, dir) == 0 && rn_vk_probe(dir, &info, error, sizeof(error)) == 0 &&
        strstr(info.device_name, "RX 7600 (RADV NAVI33)")) return YES;
    fprintf(stderr, "the offscreen hardware check requires RN_VK_DIR and an RX 7600: %s\n", error);
    return NO;
}

static int linked_compute_main(const char *kernelPath, const char *definitionsPath, const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        NSData *definitions = [NSData dataWithContentsOfFile:@(definitionsPath)];
        RedNaviMTLFunction *kernel = [RedNaviMTLFunction new];
        kernel->name = @"linked_kernel";
        kernel->bitcode = [NSData dataWithContentsOfFile:@(kernelPath)];
        kernel->type = MTLFunctionTypeKernel;
        if (!kernel->bitcode.length || !definitions.length) return 1;
        MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = (id)kernel;
        NSError *error = nil;
        RedNaviMTLComputePipelineState *missing = rn_pso_from_compute_descriptor(nil, desc, NULL, &error);
        if ((missing && missing->c) || ![error.localizedDescription containsString:@"callback"]) {
            fprintf(stderr, "missing callback did not fail with a symbol diagnostic\n");
            return 1;
        }
        id<MTLCommandQueue> queue = (id)[[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        RedNaviMTLBuffer *out = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:8 options:MTLResourceStorageModeShared];
        if (!queue || !out.contents) return 1;
        uint32_t *words = out.contents;
        NSArray<NSString *> *definitionsToLink = @[@"linked_add", @"linked_multiply"];
        const uint32_t expected[] = {7, 12};
        for (NSUInteger i = 0; i < definitionsToLink.count; i++) {
            RedNaviMTLFunction *definition = [RedNaviMTLFunction new];
            definition->name = definitionsToLink[i];
            definition->type = MTLFunctionTypeVisible;
            definition->bitcode = definitions;
            definition->specializedName = @"callback";
            definition->isSpecialized = YES;
            MTLLinkedFunctions *links = [MTLLinkedFunctions new];
            if (i == 0) links.privateFunctions = @[(id)definition];
            else links.functions = @[(id)definition];
            desc.linkedFunctions = links;
            RedNaviMTLComputePipelineState *pipeline = rn_pso_from_compute_descriptor(nil, desc, NULL, &error);
            if (!pipeline || !pipeline->c || error) {
                fprintf(stderr, "linked compute pipeline failed: %s\n", error.localizedDescription.UTF8String ?: "no pipeline");
                return 1;
            }
            words[0] = words[1] = 0xA5A5A5A5u;
            const MTLCommandBufferStatus status = compute_grid_cb(queue, ^(id<MTLComputeCommandEncoder> e) {
                [e setComputePipelineState:(id)pipeline];
                [e setBuffer:(id)out offset:0 atIndex:0];
                [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            });
            if (status != MTLCommandBufferStatusCompleted || words[0] != expected[i] || words[1] != 0xA5A5A5A5u) {
                fprintf(stderr, "callback %s produced %u and guard %#x\n", definition->name.UTF8String, words[0], words[1]);
                return 1;
            }
        }
        puts("linked-compute: missing symbol refused, two definitions under one alias produced 7 and 12 with guards intact");
        return 0;
    }
}

static int compute_grid_main(const char *path, const char *dir, BOOL hardware) {
    @autoreleasepool {
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        NSData *bits = [NSData dataWithContentsOfFile:@(path)];
        if (!bits.length) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        id<MTLCommandQueue> q = (id)queue;
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = @"grid_stamp"; f->type = MTLFunctionTypeKernel; f->bitcode = bits;
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = (id)f;
        cd.maxTotalThreadsPerThreadgroup = 8;
        NSError *error = nil;
        RedNaviMTLComputePipelineState *pso = rn_pso_from_compute_descriptor(nil, cd, NULL, &error);
        if (!pso || !pso->c || error) { fprintf(stderr, "the plug-in's compute pipeline builder refused grid_stamp: %s\n", error.description.UTF8String ?: "no pipeline"); return 1; }
        __block int ok = 1;
        if ([(id<MTLComputePipelineState>)pso maxTotalThreadsPerThreadgroup] != 8) { fprintf(stderr, "the pipeline did not keep maxTotalThreadsPerThreadgroup 8\n"); ok = 0; }
        {   // a request above the device limit is an error with no working pipeline
            cd.maxTotalThreadsPerThreadgroup = 2048;
            NSError *tooMany = nil;
            RedNaviMTLComputePipelineState *bad = rn_pso_from_compute_descriptor(nil, cd, NULL, &tooMany);
            if (!tooMany || bad) { fprintf(stderr, "maxTotalThreadsPerThreadgroup 2048 was not refused\n"); ok = 0; }
            cd.maxTotalThreadsPerThreadgroup = 8;
        }
        enum { words = 80 };
        const uint32_t sentinel = 0xA5A5A5A5u;
        RedNaviMTLBuffer *out = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:words * 4 options:MTLResourceStorageModeShared];
        RedNaviMTLBuffer *indirect = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:16 options:MTLResourceStorageModeShared];
        if (!out || !indirect) { fprintf(stderr, "no buffers\n"); return 1; }
        uint32_t *w = out.contents;
        void (^reset)(void) = ^{ for (int i = 0; i < words; i++) w[i] = sentinel; };
        int (^expectGrid)(const char *, unsigned, unsigned) = ^int(const char *what, unsigned cols, unsigned rows) {
            for (unsigned i = 0; i < words; i++) {
                const unsigned x = i % 8, y = i / 8;
                const uint32_t want = (i < 64 && x < cols && y < rows) ? 100 * y + x + 1 : sentinel;
                if (w[i] != want) { fprintf(stderr, "%s: word %u is %u, want %u\n", what, i, w[i], want); return 0; }
            }
            return 1;
        };
        void (^dispatch)(id<MTLComputeCommandEncoder>) = ^(id<MTLComputeCommandEncoder> e) { [e setComputePipelineState:(id)pso]; [e setBuffer:(id)out offset:0 atIndex:0]; };
        reset();
        if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) { dispatch(e); [e dispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)]; }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "dispatchThreads 5x3 failed\n"); ok = 0; }
        else ok = ok && expectGrid("dispatchThreads 5x3 by 4x2", 5, 3);
        reset();
        if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) { dispatch(e); [e dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)]; }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "dispatchThreadgroups 2x2 failed\n"); ok = 0; }
        else ok = ok && expectGrid("dispatchThreadgroups 2x2 by 2x2", 4, 4);
        RedNaviMTLBuffer *privateIndirect = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:16 options:MTLResourceStorageModePrivate];
        if (!privateIndirect || rn_vk_buffer_contents(privateIndirect->b)) {
            fprintf(stderr, "no unmapped indirect buffer\n");
            return 1;
        }
        uint32_t *countWords = indirect.contents;
        countWords[0] = UINT32_MAX; // guard before the three counts at offset 4
        countWords[1] = countWords[2] = 2;
        countWords[3] = 1;
        RedNaviMTLBuffer *gpuCounts = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:16 options:MTLResourceStorageModeShared];
        if (!gpuCounts) return 1;
        id<MTLCommandBuffer> (^blitAndDispatch)(RedNaviMTLBuffer *) = ^(RedNaviMTLBuffer *target) {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:(id)indirect sourceOffset:0 toBuffer:(id)target destinationOffset:0 size:16];
            [blit endEncoding];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            dispatch(e);
            [e dispatchThreadgroupsWithIndirectBuffer:(id)target indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            return cb;
        };
        for (RedNaviMTLBuffer *target in @[gpuCounts, privateIndirect]) {
            reset();
            id<MTLCommandBuffer> cb = blitAndDispatch(target);
            const char *name = target == privateIndirect ? "GPU blit to private indirect counts" : "GPU blit to shared indirect counts";
            if (cb.status != MTLCommandBufferStatusCompleted || !expectGrid(name, 4, 4)) {
                fprintf(stderr, "%s failed: %s\n", name, cb.error.localizedDescription.UTF8String ?: "wrong output");
                ok = 0;
            }
        }
        if (getenv("RN_TEST_INDIRECT_BENCH")) {
            enum { iterations = 300 };
            const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            for (unsigned i = 0; i < iterations; i++) @autoreleasepool {
                reset();
                if (blitAndDispatch(privateIndirect).status != MTLCommandBufferStatusCompleted ||
                    !expectGrid("private GPU blit plus indirect benchmark", 4, 4)) return 1;
            }
            printf("indirect-bench: %u warm private blit+dispatch iterations, mean %.3f us\n", iterations,
                (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / (iterations * 1000.0));
        }
        reset();
        if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) {
                dispatch(e);
                [e dispatchThreadgroupsWithIndirectBuffer:(id)privateIndirect indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
            }) != MTLCommandBufferStatusCompleted || !expectGrid("standalone private indirect dispatch", 4, 4)) ok = 0;
        RedNaviMTLBuffer *zero = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:16 options:MTLResourceStorageModePrivate];
        if (!zero) return 1;
        reset();
        if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) {
                dispatch(e);
                [e dispatchThreadgroupsWithIndirectBuffer:(id)zero indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
            }) != MTLCommandBufferStatusCompleted || !expectGrid("untouched private indirect counts", 0, 0)) ok = 0;
        // invalid dispatches: the command buffer fails and the buffer keeps its sentinel
        void (^refused)(const char *, void (^)(id<MTLComputeCommandEncoder>)) = ^(const char *what, void (^body)(id<MTLComputeCommandEncoder>)) {
            reset();
            if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) { dispatch(e); body(e); }) != MTLCommandBufferStatusError) { fprintf(stderr, "%s: was not refused\n", what); ok = 0; }
            if (ok && !expectGrid(what, 0, 0)) ok = 0;
        };
        refused("a zero local size", ^(id<MTLComputeCommandEncoder> e) { [e dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(0, 1, 1)]; });
        refused("a local product above the pipeline maximum (3x3)", ^(id<MTLComputeCommandEncoder> e) { [e dispatchThreads:MTLSizeMake(6, 6, 1) threadsPerThreadgroup:MTLSizeMake(3, 3, 1)]; });
        refused("groups times local above 32 bits", ^(id<MTLComputeCommandEncoder> e) { [e dispatchThreadgroups:MTLSizeMake((NSUInteger)1 << 31, 4, 1) threadsPerThreadgroup:MTLSizeMake(2, 1, 1)]; });
        refused("a grid dimension above 32 bits", ^(id<MTLComputeCommandEncoder> e) { [e dispatchThreads:MTLSizeMake((NSUInteger)1 << 33, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)]; });
        refused("an indirect dispatch with an invalid local size", ^(id<MTLComputeCommandEncoder> e) { [e dispatchThreadgroupsWithIndirectBuffer:(id)indirect indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(3, 3, 1)]; });
        refused("an indirect dispatch with out-of-range counts", ^(id<MTLComputeCommandEncoder> e) { [e dispatchThreadgroupsWithIndirectBuffer:(id)indirect indirectBufferOffset:8 threadsPerThreadgroup:MTLSizeMake(2, 2, 1)]; });
        if (!hardware) {
            // Keep malformed GPU counts on the software ICD. If validation
            // regresses, these counts must never reach the live display GPU.
            countWords[1] = UINT32_MAX;
            refused("an indirect grid dimension that overflows", ^(id<MTLComputeCommandEncoder> e) {
                [e dispatchThreadgroupsWithIndirectBuffer:(id)indirect indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
            });
            reset();
            if (blitAndDispatch(privateIndirect).status != MTLCommandBufferStatusError ||
                !expectGrid("GPU-written overflow", 0, 0)) ok = 0;
            countWords[1] = 2;
            countWords[2] = 65536;
            refused("an indirect grid with too many workgroups", ^(id<MTLComputeCommandEncoder> e) {
                [e dispatchThreadgroupsWithIndirectBuffer:(id)indirect indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
            });
        }
        {
            RedNaviMTLComputePipelineState *pipelines[2];
            NSArray<NSString *> *names = @[@"indirect_counts", @"indirect_grid"];
            for (unsigned i = 0; i < 2; i++) {
                RedNaviMTLFunction *fn = [RedNaviMTLFunction new];
                fn->name = names[i]; fn->type = MTLFunctionTypeKernel; fn->bitcode = bits;
                cd.computeFunction = (id)fn;
                NSError *compileError = nil;
                pipelines[i] = rn_pso_from_compute_descriptor(nil, cd, NULL, &compileError);
                if (!pipelines[i] || compileError) {
                    fprintf(stderr, "%s: %s\n", names[i].UTF8String, compileError.localizedDescription.UTF8String ?: "no pipeline");
                    return 1;
                }
            }
            RedNaviMTLComputePipelineState *producer = pipelines[0], *consumer = pipelines[1];
            reset();
            if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) {
                [e setComputePipelineState:(id)producer];
                [e setBuffer:(id)privateIndirect offset:0 atIndex:0];
                [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [e setComputePipelineState:(id)consumer];
                [e setBuffer:(id)out offset:0 atIndex:0];
                [e dispatchThreadgroupsWithIndirectBuffer:(id)privateIndirect indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(2, 1, 2)];
            }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "GPU-produced indirect grid failed\n"); ok = 0; }
            const uint32_t want[] = {4, 3, 4, 2, 3, 2};
            if (memcmp(w, want, sizeof(want)) || w[6] != sentinel || w[79] != sentinel) {
                fprintf(stderr, "indirect grid builtins: got %u,%u,%u threads and %u,%u,%u groups\n", w[0], w[1], w[2], w[3], w[4], w[5]);
                ok = 0;
            }
        }
        // an empty direct grid is a valid no-op
        reset();
        if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) {
                dispatch(e);
                [e dispatchThreads:MTLSizeMake(0, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
                [e dispatchThreadgroups:MTLSizeMake(2, 0, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
            }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "an empty grid was not a no-op\n"); ok = 0; }
        else ok = ok && expectGrid("empty grids", 0, 0);
        reset();
        if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) { dispatch(e); [e dispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)]; }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the dispatch after the refusals failed\n"); ok = 0; }
        else ok = ok && expectGrid("dispatch after the refusals", 5, 3);
        {   // encoder execution status of a failure while running: the first encoder's dispatch completes, the second's fails when it runs (its buffer offset is at the end of
            // the buffer), the third never runs
            RedNaviMTLBuffer *later = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:words * 4 options:MTLResourceStorageModeShared];
            uint32_t *lw = later.contents;
            for (int i = 0; i < words; i++) lw[i] = sentinel;
            reset();
            MTLCommandBufferDescriptor *bd = [MTLCommandBufferDescriptor new];
            bd.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
            id<MTLCommandBuffer> cb = [q commandBufferWithDescriptor:bd];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            e.label = @"runs";
            dispatch(e);
            [e dispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
            [e endEncoding];
            e = [cb computeCommandEncoder];
            e.label = @"fails";
            [e insertDebugSignpost:@"bad offset"];
            [e setComputePipelineState:(id)pso];
            [e setBuffer:(id)out offset:words * 4 atIndex:0];
            [e dispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
            [e endEncoding];
            e = [cb computeCommandEncoder];
            e.label = @"never runs";
            [e setComputePipelineState:(id)pso];
            [e setBuffer:(id)later offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            NSArray<id<MTLCommandBufferEncoderInfo>> *infos = cb.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
            if (cb.status != MTLCommandBufferStatusError || infos.count != 3 ||
                ![infos[0].label isEqualToString:@"runs"] || infos[0].errorState != MTLCommandEncoderErrorStateCompleted ||
                ![infos[1].label isEqualToString:@"fails"] || infos[1].errorState != MTLCommandEncoderErrorStateFaulted || ![infos[1].debugSignposts isEqualToArray:@[@"bad offset"]] ||
                ![infos[2].label isEqualToString:@"never runs"] || infos[2].errorState != MTLCommandEncoderErrorStatePending) {
                fprintf(stderr, "encoder execution status: status %ld, %lu infos, states %ld %ld %ld; want an error with completed, faulted, pending\n", (long)cb.status, (unsigned long)infos.count,
                    infos.count > 0 ? (long)infos[0].errorState : -1L, infos.count > 1 ? (long)infos[1].errorState : -1L, infos.count > 2 ? (long)infos[2].errorState : -1L);
                ok = 0;
            }
            ok = ok && expectGrid("the encoder that completed before the failure", 5, 3);
            for (int i = 0; i < words; i++) if (lw[i] != sentinel) { fprintf(stderr, "the encoder after the failure wrote word %d\n", i); ok = 0; break; }
        }
        if (ok) printf("compute-grid: exact direct and indirect grids; GPU-written shared and private counts, grid-size builtins, empty counts, buffer bounds, pipeline limit, and encoder states passed%s\n",
            hardware ? "" : ", including malformed GPU counts");
        return ok ? 0 : 1;
    }
}

// Depth comparison by the shader's use of a sampler (tests/host/metal_depth_compare.ll, synthetic AIR, not Apple compiler output), through the plug-in's compute pipeline builder,
// compute encoder and commit on the SwiftShader CPU ICD only. The depth texture holds 0.5 everywhere; the kernel compares 0.25 and 0.75 against it with the bound sampler and
// with a constexpr greater_equal sampler, and samples it once without comparison. `staticKnown`: the translator reports the constexpr sampler's compare function.
static int depth_compare_main(const char *path, const char *dir, BOOL staticKnown) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        NSData *bits = [NSData dataWithContentsOfFile:@(path)];
        if (!bits.length) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        id<MTLCommandQueue> q = (id)queue;
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = @"depth_compare_probe"; f->type = MTLFunctionTypeKernel; f->bitcode = bits;
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = (id)f;
        NSError *error = nil;
        RedNaviMTLComputePipelineState *pso = rn_pso_from_compute_descriptor(nil, cd, NULL, &error);
        if (!pso || !pso->c || error) { fprintf(stderr, "the plug-in's compute pipeline builder refused depth_compare_probe: %s\n", error.description.UTF8String ?: "no pipeline"); return 1; }
        unsigned plain = 0, compared = 0, unmarked = 0;                   // the two uses of sampler 0 are two bindings: one compares, one does not
        for (unsigned i = 0; i < pso->nbind; i++) {
            if ((pso->kind[i] & 0xff) != RN_VK_SAMPLER || pso->metalIndex[i] != 0) continue;
            const unsigned use = (pso->kind[i] >> 8) & 3u;
            if (use == RN_SAMPLER_USE_COMPARE) compared++; else if (use == RN_SAMPLER_USE_PLAIN) plain++; else unmarked++;
        }
        if (plain != 1 || compared != 1 || unmarked) { fprintf(stderr, "sampler 0 is bound %u times plainly, %u times compared, %u times unmarked; want 1, 1, 0\n", plain, compared, unmarked); return 1; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:2 height:2 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModePrivate;
        RedNaviMTLTexture *depth = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:td];
        RedNaviMTLBuffer *seed = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:16 options:MTLResourceStorageModeShared];
        RedNaviMTLBuffer *out = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:32 options:MTLResourceStorageModeShared];
        if (!depth || !seed || !out) { fprintf(stderr, "no depth texture or buffers (%s)\n", rn_vk_image_last_error()); return 1; }
        for (int i = 0; i < 4; i++) ((float *)seed.contents)[i] = 0.5f;
        if (depth_blit_cb(q, ^(id<MTLBlitCommandEncoder> e) {
                [e copyFromBuffer:(id)seed sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:16 sourceSize:MTLSizeMake(2, 2, 1) toTexture:(id)depth destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "seeding the depth texture failed\n"); return 1; }
        const struct { const char *name; MTLCompareFunction fn; float lower, upper; BOOL lod; } trials[] = {
            {"never (the descriptor default)", MTLCompareFunctionNever, 0, 0, NO}, {"less", MTLCompareFunctionLess, 1, 0, NO}, {"greater", MTLCompareFunctionGreater, 0, 1, NO},
            {"always", MTLCompareFunctionAlways, 1, 1, NO}, {"less-equal with encoder LOD clamps", MTLCompareFunctionLessEqual, 1, 0, YES},
            {"never with encoder LOD clamps", MTLCompareFunctionNever, 0, 0, YES},
        };
        int ok = 1;
        for (unsigned t = 0; t < sizeof(trials) / sizeof(trials[0]); t++) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.compareFunction = trials[t].fn;
            RedNaviMTLSamplerState *state = rn_new_sampler_state(nil, sd);
            if (!state) { fprintf(stderr, "%s: no sampler state\n", trials[t].name); return 1; }
            // one state gives two Vulkan samplers: the one of a compare use compares (with Never too), the one of a plain use does not
            rn_vk_sampler *asCompared = [state samplerForUse:RN_SAMPLER_USE_COMPARE hasLod:NO lodMin:0 lodMax:0], *asPlain = [state samplerForUse:RN_SAMPLER_USE_PLAIN hasLod:NO lodMin:0 lodMax:0];
            if (!asCompared || !asPlain || asCompared == asPlain || (trials[t].fn == MTLCompareFunctionNever ? asPlain : asCompared) != state->s ||
                [state samplerForUse:RN_SAMPLER_USE_UNKNOWN hasLod:NO lodMin:0 lodMax:0] != state->s) {
                fprintf(stderr, "%s: the sampler state does not keep one sampler per use\n", trials[t].name); ok = 0; continue;
            }
            uint32_t *w = out.contents;
            for (int i = 0; i < 8; i++) w[i] = 0xA5A5A5A5u;
            const BOOL lod = trials[t].lod;
            if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:(id)pso];
                    [e setTexture:(id)depth atIndex:0];
                    if (lod) [e setSamplerState:(id)state lodMinClamp:0.0f lodMaxClamp:3.0f atIndex:0]; else [e setSamplerState:(id)state atIndex:0];
                    [e setBuffer:(id)out offset:0 atIndex:0];
                    [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                }) != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s: the dispatch failed\n", trials[t].name); ok = 0; continue; }
            const float *r = out.contents;
            const float want[5] = {trials[t].lower, trials[t].upper, 0.0f, staticKnown ? 1.0f : 0.0f, 0.5f};
            for (int i = 0; i < 5; i++)
                if (r[i] != want[i]) { fprintf(stderr, "%s: out[%d] is %g (%08x), want %g\n", trials[t].name, i, r[i], w[i], want[i]); ok = 0; }
            for (int i = 5; i < 8; i++) if (w[i] != 0xA5A5A5A5u) { fprintf(stderr, "%s: word %d past the results was written\n", trials[t].name, i); ok = 0; }
        }
        if (ok) printf("depth-compare: the bound sampler compares by its descriptor's function where the kernel compares (never 0/0, less 1/0, greater 0/1, always 1/1, also with encoder LOD clamps) and returns the depth 0.5 where it does not; the constexpr greater_equal sampler gives 0/%d (%s)\n",
            staticKnown ? 1 : 0, staticKnown ? "its function is reported by the translator" : "this translator does not report its function: Never");
        return ok ? 0 : 1;
    }
}

// The facts behind Metal's per-pipeline compute queries (tests/host/metal_kernel_facts.ll, synthetic AIR): static threadgroup memory and the function's own thread cap, through
// the plug-in's compute pipeline builder and a real dispatch on the SwiftShader CPU ICD only. `reported`: the translator reports the facts (RN_AIR_KERNEL_FACTS).
static int kernel_facts_main(const char *path, const char *dir, BOOL reported) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir)) return 2;
        NSData *bits = [NSData dataWithContentsOfFile:@(path)];
        if (!bits.length) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        id<MTLCommandQueue> q = (id)queue;
        RedNaviMTLFunction *f = [RedNaviMTLFunction new];
        f->name = @"facts_probe"; f->type = MTLFunctionTypeKernel; f->bitcode = bits;
        const NSUInteger deviceLimit = rn_vk_max_compute_threads(rn_vk_shared());
        if (deviceLimit < 8) { fprintf(stderr, "unsupported: the device runs fewer than 8 threads per threadgroup\n"); return 1; }
        int ok = 1;
        RedNaviMTLComputePipelineState *pso = nil;
        const struct { NSUInteger request, withCap, without; } builds[] = {{0, 4, deviceLimit}, {8, 4, 8}, {2, 2, 2}};   // the least of the request, the function's cap and the device
        for (unsigned b = 0; b < sizeof(builds) / sizeof(builds[0]); b++) {
            MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
            cd.computeFunction = (id)f;
            cd.maxTotalThreadsPerThreadgroup = builds[b].request;
            NSError *error = nil;
            RedNaviMTLComputePipelineState *p = rn_pso_from_compute_descriptor(nil, cd, NULL, &error);
            if (!p || !p->c || error) { fprintf(stderr, "the plug-in's compute pipeline builder refused facts_probe: %s\n", error.description.UTF8String ?: "no pipeline"); return 1; }
            const NSUInteger want = reported ? builds[b].withCap : builds[b].without, got = [(id<MTLComputePipelineState>)p maxTotalThreadsPerThreadgroup];
            if (got != want) { fprintf(stderr, "a request of %lu gives maxTotalThreadsPerThreadgroup %lu, want %lu\n", (unsigned long)builds[b].request, (unsigned long)got, (unsigned long)want); ok = 0; }
            const NSUInteger staticBytes = [(id<MTLComputePipelineState>)p staticThreadgroupMemoryLength];
            if (staticBytes != (reported ? 32u : 0u)) { fprintf(stderr, "staticThreadgroupMemoryLength is %lu, want %u\n", (unsigned long)staticBytes, reported ? 32u : 0u); ok = 0; }
            if (!b) pso = p;
        }
        RedNaviMTLBuffer *out = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:48 options:MTLResourceStorageModeShared];
        if (!out) { fprintf(stderr, "no buffer\n"); return 1; }
        uint32_t *w = out.contents;
        for (int concurrent = 0; concurrent < 2; concurrent++) {            // the same dispatch through a serial and a concurrent encoder
            for (int i = 0; i < 12; i++) w[i] = 0xA5A5A5A5u;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> e = concurrent ? [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent] : [cb computeCommandEncoder];
            if (e.dispatchType != (concurrent ? MTLDispatchTypeConcurrent : MTLDispatchTypeSerial)) { fprintf(stderr, "the encoder does not report the dispatch type it was made with\n"); ok = 0; }
            [e setComputePipelineState:(id)pso];
            [e setBuffer:(id)out offset:0 atIndex:0];
            [e dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "the dispatch failed: %s\n", cb.error.description.UTF8String ?: "-"); ok = 0; continue; }
            for (int i = 0; i < 12; i++) {
                const uint32_t want = i < 8 ? 7u + (uint32_t)i : 0xA5A5A5A5u;
                if (w[i] != want) { fprintf(stderr, "%s: word %d is %u, want %u\n", concurrent ? "concurrent" : "serial", i, w[i], want); ok = 0; }
            }
        }
        if (reported) {                                                   // a threadgroup of more threads than the function was written for is refused, with nothing written
            for (int i = 0; i < 12; i++) w[i] = 0xA5A5A5A5u;
            if (compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) {
                    [e setComputePipelineState:(id)pso];
                    [e setBuffer:(id)out offset:0 atIndex:0];
                    [e dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
                }) != MTLCommandBufferStatusError) { fprintf(stderr, "a threadgroup of 8 threads was not refused by a function capped at 4\n"); ok = 0; }
            for (int i = 0; i < 12; i++) if (w[i] != 0xA5A5A5A5u) { fprintf(stderr, "the refused dispatch wrote word %d\n", i); ok = 0; }
        }
        if (ok) printf("kernel-facts: %s; a dispatch of 8 threads in threadgroups of 4 writes 7..14 through serial and concurrent encoders, guards intact\n",
            reported ? "staticThreadgroupMemoryLength 32 for 20 static bytes, maxTotalThreadsPerThreadgroup capped at the function's 4 (requests 0, 8, 2 give 4, 4, 2), a threadgroup of 8 refused"
                     : "this translator does not report the facts: staticThreadgroupMemoryLength 0 and the device limit");
        return ok ? 0 : 1;
    }
}

// An Apple-built, precompiled `texture2d_ms` read shader (the local VFX default.metallib: the full-screen triangle vertex function and the fragment function that averages every sample of a
// texture2d_ms<float, read> at texture 0) through the plug-in's library loader, pipeline builder, reflection, encoder and readback on the SwiftShader CPU ICD. The library is read from its
// own path and never copied; the seed fragment is the synthetic sample_seed of tests/host/metal_msaa_samples.ll. Not a test of the Apple driver or of any hardware.
static int apple_msaa_pass(id<MTLCommandQueue> q, id target, MTLClearColor clear, id pso, id bound, const char *what) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = target;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].clearColor = clear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    if (!enc) { fprintf(stderr, "%s: no encoder\n", what); return 0; }
    if (pso) {
        [enc setRenderPipelineState:pso];
        if (bound) [enc setFragmentTexture:bound atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { fprintf(stderr, "%s: command buffer status %ld: %s\n", what, (long)cb.status, cb.error.description.UTF8String ?: "-"); return 0; }
    return 1;
}

static int apple_msaa_all(const char *what, id<MTLTexture> tex, uint32_t want) {
    uint32_t px[256];
    for (int i = 0; i < 256; i++) px[i] = 0xA5A5A5A5u;
    [tex getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    for (int i = 0; i < 256; i++)
        if (px[i] != want) { fprintf(stderr, "%s: pixel (%d,%d) is %08x, want %08x\n", what, i % 16, i / 16, px[i], want); return 0; }
    return 1;
}

static int apple_msaa_main(const char *libPath, const char *seedPath, const char *dir, BOOL hardware) {
    @autoreleasepool {
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        if (rn_env_flags()->framebufferFetch) { fprintf(stderr, "apple-msaa requires framebuffer fetch disabled (RN_MTL_FRAMEBUFFER_FETCH=0): it reads a different texture, not [[color(n)]]\n"); return 2; }
        NSData *blob = [NSData dataWithContentsOfFile:@(libPath)], *seedBits = [NSData dataWithContentsOfFile:@(seedPath)];
        if (!blob.length || !seedBits.length) { fprintf(stderr, "cannot read the metallib or the seed bitcode\n"); return 1; }
        NSError *error = nil;
        RedNaviMTLLibrary *lib = [[RedNaviMTLLibrary alloc] initWithDevice:nil data:blob error:&error];
        if (!lib) { fprintf(stderr, "the plug-in's library loader refused %s: %s\n", libPath, error.description.UTF8String ?: "-"); return 1; }
        RedNaviMTLFunction *vs = (RedNaviMTLFunction *)[lib newFunctionWithName:@"vfx_draw_fullscreen_triangle_vertex"];
        RedNaviMTLFunction *fs = (RedNaviMTLFunction *)[lib newFunctionWithName:@"vfx_draw_fullscreen_fragment_ms"];
        if (!vs || !fs || vs->type != MTLFunctionTypeVertex || fs->type != MTLFunctionTypeFragment || !vs->bitcode.length || !fs->bitcode.length || vs->msTexMask || fs->msTexMask) {
            fprintf(stderr, "the library lacks the expected vertex and fragment functions, or they carry a multisample texture mask\n");
            return 1;
        }
        // the read pipeline: Apple's own pair, one single-sample BGRA8 target; the reflection must show texture 0 as a multisample texture
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = (id)vs;
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        RedNaviMTLRenderPipelineState *vertexOnly = rn_render_pso_from_descriptor(nil, rd, NULL, &error);
        if (!vertexOnly || vertexOnly->dead || error) { fprintf(stderr, "could not build the vertex-only control\n"); return 1; }
        RNHostFunctionCarrier *carrier = [RNHostFunctionCarrier new];
        carrier.bitcodeData = blob;
        carrier.functionType = MTLFunctionTypeFragment;
        carrier.name = @"absent_fragment";
        rd.fragmentFunction = (id)carrier;
        if (rn_render_pso_from_descriptor(nil, rd, NULL, &error) || error.code != MTLLibraryErrorFunctionNotFound) {
            fprintf(stderr, "a missing fragment was accepted after caching a vertex-only pipeline\n");
            return 1;
        }
        carrier.name = fs.name;
        MTLRenderPipelineReflection *refl = nil;
        RedNaviMTLRenderPipelineState *readPso = rn_render_pso_from_descriptor(nil, rd, &refl, &error);
        if (!readPso || readPso->dead || !refl) { fprintf(stderr, "the plug-in's pipeline builder refused Apple's read pipeline or gave no reflection: %s\n", error.description.UTF8String ?: "dead pipeline"); return 1; }
        BOOL sawMs = NO;
        for (RedNaviMTLBinding *b in ((RedNaviMTLRenderPipelineReflection *)refl)->fragment_)
            if (b->type_ == MTLBindingTypeTexture && b->index_ == 0) sawMs = b->texType_ == MTLTextureType2DMultisample;
        if (!sawMs) { fprintf(stderr, "the reflection does not show fragment texture 0 as a multisample texture\n"); return 1; }
        // the seed pipeline: Apple's full-screen vertex function and the synthetic per-sample fragment, 4x
        RedNaviMTLFunction *seed = [RedNaviMTLFunction new];
        seed->name = @"sample_seed"; seed->type = MTLFunctionTypeFragment; seed->bitcode = seedBits;
        MTLRenderPipelineDescriptor *sd = [MTLRenderPipelineDescriptor new];
        sd.vertexFunction = (id)vs; sd.fragmentFunction = (id)seed; sd.rasterSampleCount = 4;
        sd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        RedNaviMTLRenderPipelineState *seedPso = rn_render_pso_from_descriptor(nil, sd, NULL, &error);
        if (!seedPso || seedPso->dead) { fprintf(stderr, "the plug-in's pipeline builder refused the seed pipeline: %s\n", error.description.UTF8String ?: "dead pipeline"); return 1; }
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; md.storageMode = MTLStorageModePrivate;
        MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
        od.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; od.storageMode = MTLStorageModeShared;
        RedNaviMTLTexture *ms = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:md], *out = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:od];
        RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        if (!ms || !out || !queue) { fprintf(stderr, "no multisampled texture, target or queue (%s)\n", rn_vk_image_last_error()); return 1; }
        id<MTLCommandQueue> q = (id)queue;
        const MTLClearColor distinct = MTLClearColorMake(0.5, 0.25, 0.75, 1.0);
        // trial 1: the synthetic seed fills the four samples (sample 0 red, 1-3 blue, 0.8 each); Apple's shader must average them: red 51, green 0, blue 153. Sample 0 alone would be red, the last alone blue.
        if (!apple_msaa_pass(q, (id)ms, MTLClearColorMake(0, 1, 0, 1), (id)seedPso, nil, "the seed pass") ||
            !apple_msaa_pass(q, (id)out, distinct, (id)readPso, (id)ms, "Apple's read pass") || !apple_msaa_all("the averaged seed", (id)out, 0xff330099)) return 1;
        // trial 2: a clear only (no draws) to a uniform green, read by the same pipeline
        if (!apple_msaa_pass(q, (id)ms, MTLClearColorMake(0, 1, 0, 1), nil, nil, "the clear pass") ||
            !apple_msaa_pass(q, (id)out, distinct, (id)readPso, (id)ms, "Apple's read pass after a clear") || !apple_msaa_all("the cleared texture", (id)out, 0xff00ff00)) return 1;
        printf("apple-msaa (%s): rejected the missing fragment, resolved the VFX multisample reader, and matched both 256-pixel readbacks\n",
               hardware ? "RX 7600" : "SwiftShader");
        return 0;
    }
}

static int read_library(const char *path) {
    @autoreleasepool {
        NSData *blob = [NSData dataWithContentsOfFile:@(path)];
        if (!blob.length) { fprintf(stderr, "cannot read %s\n", path); return 1; }
        NSError *error = nil;
        RedNaviMTLLibrary *lib = [[RedNaviMTLLibrary alloc] initWithDevice:nil data:blob error:&error];
        if (!lib || !lib.functionNames.count) { fprintf(stderr, "library rejected: %s\n", error.description.UTF8String ?: "no functions"); return 1; }
        for (NSString *name in @[lib.functionNames.firstObject, lib.functionNames.lastObject]) {
            RedNaviMTLFunction *f = (RedNaviMTLFunction *)[lib newFunctionWithName:name];
            if (!f || !f->bitcode.length) { fprintf(stderr, "function %s has no bitcode\n", name.UTF8String); return 1; }
            RNHostFunctionCarrier *carrier = [RNHostFunctionCarrier new];
            carrier.name = name;
            carrier.functionType = f.functionType;
            carrier.bitcodeData = blob;
            RedNaviMTLFunction *embedded = rn_ensure_function(nil, carrier);
            if (!embedded || ![embedded->bitcode isEqual:f->bitcode] || ![embedded.name isEqual:name]) {
                fprintf(stderr, "embedded library returned the wrong entry for %s\n", name.UTF8String);
                return 1;
            }
        }
        printf("%s: %lu functions, first %s, last %s: OK\n", path, (unsigned long)lib.functionNames.count, lib.functionNames.firstObject.UTF8String, lib.functionNames.lastObject.UTF8String);
    }
    return 0;
}

static int hazard_graph_main(const char *dir) {
    @autoreleasepool {
        if (!rn_test_swiftshader_dir(dir) || !rn_async_frames_enabled()) return 2;
        return rn_test_hazard_graph(^id<MTLCommandQueue> {
            return (id)[[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        }, ^id<MTLEvent> {
            return (id)[[RedNaviMTLSharedEvent alloc] initLocalWithDevice:nil];
        }, ^id<MTLBuffer>(NSUInteger length, MTLResourceOptions options) {
            return (id)[[RedNaviMTLBuffer alloc] initWithDevice:nil length:length options:options];
        });
    }
}

static void test_buffer_initial_contents(id<MTLCommandQueue> queue) {
    enum { bytes = 64 * 1024 };
    id<MTLDevice> device = queue.device;
    void *input = NULL;
    assert(!posix_memalign(&input, (size_t)getpagesize(), bytes));
    for (unsigned i = 0; i < bytes; i++) ((uint8_t *)input)[i] = (uint8_t)(i * 19 + (i >> 8));
    NSData *saved = [NSData dataWithBytes:input length:bytes];
    id<MTLBuffer> shared = [device newBufferWithBytes:input length:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> managed = [device newBufferWithBytes:input length:bytes options:MTLResourceStorageModeManaged];
    id<MTLBuffer> local = [device newBufferWithBytes:input length:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> host = [device newBufferWithBytesNoCopy:input length:bytes options:MTLResourceStorageModeShared
        deallocator:^(void *p, NSUInteger n) { assert(n == bytes); free(p); }];
    assert(shared && managed && local && host && host.contents == input);
    memset(input, 0x65, bytes);
    assert(!memcmp(shared.contents, saved.bytes, bytes) && !memcmp(managed.contents, saved.bytes, bytes));
    RedNaviMTLBuffer *shadowed = (id)managed;
    if (shadowed->cpuShadow) {
        // Discard an encoded upload, with another CPU write pending. The
        // next submission still needs the entire initial contents.
        rn_vk_render_batch *batch = rn_vk_render_batch_begin(rn_vk_shared());
        assert(batch);
        assert([RedNaviMTLBuffer flushDirtyManagedInBatch:batch] == 1 && !shadowed->hasDirtyRange_);
        [managed didModifyRange:NSMakeRange(32, 16)];
        rn_vk_render_batch_abort(batch);
        assert(shadowed->hasDirtyRange_ && !shadowed->dirtyLo_ && shadowed->dirtyHi_ == bytes);
    }
    id<MTLBuffer> out = [device newBufferWithLength:4 * bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    NSUInteger offset = 0;
    for (id<MTLBuffer> source in @[shared, managed, local, host]) {
        [blit copyFromBuffer:source sourceOffset:0 toBuffer:out destinationOffset:offset size:bytes];
        offset += bytes;
    }
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted);
    const uint8_t *result = out.contents;
    for (unsigned i = 0; i < 3; i++) assert(!memcmp(result + i * bytes, saved.bytes, bytes));
    for (unsigned i = 3 * bytes; i < 4 * bytes; i++) assert(result[i] == 0x65);
    if (shadowed->cpuShadow) assert(!shadowed->hasDirtyRange_);
}

static void test_managed_upload_retry(id<MTLDevice> device) {
    enum { bytes = 64 * 1024, count = 8 };
    rn_vk *vk = rn_vk_shared();
    RedNaviMTLBuffer *buffers[count];
    for (unsigned i = 0; i < count; i++) {
        buffers[i] = (id)[device newBufferWithLength:bytes options:MTLResourceStorageModeManaged];
        assert(buffers[i] && buffers[i].contents);
        if (!buffers[i]->cpuShadow) {
            assert(!rn_env_flags()->privateVram || !rn_env_flags()->managedVram);
            return;
        }
        memset(buffers[i].contents, 0x35 + i, bytes);
        [buffers[i] didModifyRange:NSMakeRange(4, 8)];
    }
    // More than four first writes spill the inline initialization log.
    // Aborting must undo all of them, including a second CPU modification.
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
    assert(batch && [RedNaviMTLBuffer flushDirtyManagedInBatch:batch] == 1);
    [buffers[0] didModifyRange:NSMakeRange(12, 4)];
    rn_vk_render_batch_abort(batch);
    assert(atomic_load(&g_managed_dirty) == count);
    for (unsigned i = 0; i < count; i++) {
        assert(buffers[i]->dirtyLo_ == 4 && buffers[i]->dirtyHi_ == (i ? 12 : 16));
    }
    uint64_t serial = rn_vk_submitted_serial(vk);
    assert([RedNaviMTLBuffer flushDirtyManagedSync:vk] && rn_vk_submitted_serial(vk) == serial + 1);
    assert([RedNaviMTLBuffer flushDirtyManagedSync:vk] && rn_vk_submitted_serial(vk) == serial + 1);
    id<MTLBuffer> out = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    assert(out && out.contents);
    for (unsigned i = 0; i < count; i++) {
        assert(rn_vk_buffer_copy(vk, buffers[i]->b, 0, ((RedNaviMTLBuffer *)out)->b, 0, bytes));
        const uint8_t *p = out.contents;
        for (unsigned j = 0; j < bytes; j++) assert(p[j] == (j >= 4 && j < (i ? 12 : 16) ? 0x35 + i : 0));
    }
    // A global upload can include a buffer absent from this frame's records.
    __weak RedNaviMTLBuffer *weak;
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) RedNaviMTLBuffer *owner =
            (id)[device newBufferWithLength:bytes options:MTLResourceStorageModeManaged];
        assert(owner && owner->cpuShadow);
        [owner didModifyRange:NSMakeRange(0, bytes)];
        weak = owner;
        batch = rn_vk_render_batch_begin_async(vk);
        assert(batch && [RedNaviMTLBuffer flushDirtyManagedInBatch:batch] == 1);
        assert(!rn_vk_render_batch_submit(batch));
    }
    @autoreleasepool { assert(weak); }
    assert(!rn_vk_render_batch_retire(batch) && !weak && !atomic_load(&g_managed_dirty));
}

static void test_managed_no_copy(id<MTLCommandQueue> queue) {
    enum { bytes = 64 * 1024 };
    void *pages = NULL;
    assert(!posix_memalign(&pages, (size_t)getpagesize(), bytes));
    memset(pages, 0x61, bytes);
    id<MTLBuffer> host = [queue.device newBufferWithBytesNoCopy:pages length:bytes options:MTLResourceStorageModeManaged
        deallocator:^(void *p, NSUInteger n) { assert(n == bytes); free(p); }];
    assert(host && host.contents == pages && host.storageMode == MTLStorageModeManaged);
    memset(pages, 0x92, bytes);
    [host didModifyRange:NSMakeRange(0, bytes)];
    id<MTLBuffer> out = [queue.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:host sourceOffset:0 toBuffer:out destinationOffset:0 size:bytes];
    [blit fillBuffer:host range:NSMakeRange(8, 16) value:0x58];
    [blit synchronizeResource:host];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted);
    const uint8_t *read = out.contents, *published = host.contents;
    for (unsigned i = 0; i < bytes; i++) {
        assert(read[i] == 0x92);
        assert(published[i] == (i >= 8 && i < 24 ? 0x58 : 0x92));
    }
}

static void test_no_copy_lifetime(id<MTLCommandQueue> queue) {
    const size_t bytes = 128u << 10;
    void *pages = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(pages != MAP_FAILED);
    dispatch_semaphore_t released = dispatch_semaphore_create(0);
    __block atomic_uint calls = 0;
    BOOL imported;
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        @autoreleasepool {
            id<MTLBuffer> buffer = [queue.device newBufferWithBytesNoCopy:pages length:bytes options:0
                deallocator:^(void *p, NSUInteger n) {
                    assert(!atomic_fetch_add(&calls, 1) && p == pages && n == bytes);
                    const uint8_t *data = p;
                    for (size_t i = 0; i < n; i++) assert(data[i] == (i < 16 || i >= n - 4 ? 0 : 0x83));
                    assert(!munmap(p, n));
                    dispatch_semaphore_signal(released);
                }];
            assert(buffer && buffer.contents == pages);
            imported = ((RedNaviMTLBuffer *)buffer)->userZeroCopy;
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit fillBuffer:buffer range:NSMakeRange(16, bytes - 20) value:0x83];
            [blit endEncoding];
        }
        assert(!atomic_load(&calls));
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusCompleted);
    }
    assert(!dispatch_semaphore_wait(released, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    assert(atomic_load(&calls) == 1);
    printf("No-copy deallocator after writeback (%s): PASS\n", imported ? "imported" : "mirror");
}

static void test_no_copy_ranges(id<MTLCommandQueue> queue) {
    if (rn_env_flags()->noCopyHostImport && rn_vk_supports_host_buffer_import(rn_vk_shared())) return;
    const NSUInteger page = getpagesize(), bytes = 16 * page;
    uint8_t *pages = mmap(NULL, 2 * bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(pages != MAP_FAILED);
    memset(pages, 0x88, 2 * bytes);
    uint8_t *dst = pages + bytes;
    id<MTLBuffer> input = [queue.device newBufferWithBytesNoCopy:pages length:bytes options:0 deallocator:nil];
    id<MTLBuffer> output = [queue.device newBufferWithBytesNoCopy:dst length:bytes options:0 deallocator:nil];
    RedNaviMTLBuffer *a = (id)input, *b = (id)output;
    assert(a && b && a->callerBacked && b->callerBacked && !a->userZeroCopy && !b->userZeroCopy);
    NSMutableData *expected = [NSMutableData dataWithLength:bytes];
    uint8_t *want = expected.mutableBytes;
    id<MTLEvent> event = [queue.device newEvent];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    const unsigned count = RN_VK_BUFFER_COPY_REGIONS + 5;
    for (unsigned i = 0; i < count; i++)
        [blit copyFromBuffer:input sourceOffset:i * 32 toBuffer:output destinationOffset:16 + i * 16 size:8];
    [blit copyFromBuffer:input sourceOffset:bytes - 8 toBuffer:output destinationOffset:bytes - 12 size:8];
    [blit endEncoding];
    [cb encodeSignalEvent:event value:1];
    [cb encodeWaitForEvent:event value:1];
    blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:output sourceOffset:16 toBuffer:output destinationOffset:18 size:8];
    [blit fillBuffer:output range:NSMakeRange(31, 5) value:0x37];
    [blit endEncoding];
    // CPU writes after encoding must be visible, including the unmodified
    // holes. Neither endpoint may access an unrelated protected page.
    for (NSUInteger i = 0; i < bytes; i++) pages[i] = (uint8_t)(i * 11 + (i >> 8));
    memset(dst, 0x56, bytes);
    memcpy(want, dst, bytes);
    for (unsigned i = 0; i < count; i++) memcpy(want + 16 + 16 * i, pages + 32 * i, 8);
    memcpy(want + bytes - 12, pages + bytes - 8, 8);
    memmove(want + 18, want + 16, 8);
    memset(want + 31, 0x37, 5);
    assert(!mprotect(pages + 2 * page, page, PROT_NONE) && !mprotect(dst + 2 * page, page, PROT_NONE));
    [cb commit];
    [cb waitUntilCompleted];
    assert(!mprotect(pages + 2 * page, page, PROT_READ | PROT_WRITE) && !mprotect(dst + 2 * page, page, PROT_READ | PROT_WRITE));
    assert(cb.status == MTLCommandBufferStatusCompleted && !a->userGone && !b->userGone && !memcmp(dst, want, bytes));

    // A rejected tail must not publish an earlier fill from the abandoned segment.
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit fillBuffer:output range:NSMakeRange(4, 16) value:0xa9];
    [blit copyFromBuffer:input sourceOffset:0 toBuffer:output destinationOffset:bytes - 4 size:8];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusError && !memcmp(dst, want, bytes));

    // Revoke permission after a successful VM-cache lookup. A read-only
    // page late in the range must not cause a partial publication.
    assert(rn_range_live(dst, bytes, true));
    assert(!mprotect(dst + 12 * page, page, PROT_READ));
    const long ro = atomic_load(&g_nocopy_ro);
    memset(rn_vk_buffer_contents(b->b), 0x39, bytes);
    assert(!rn_sync_no_copy_range(b, NO, 0, bytes));
    assert(atomic_load(&g_nocopy_ro) == ro + 1 && !b->userGone && !memcmp(dst, want, bytes));

    // A later destination can invalidate a segment, not just the last
    // chunk of a single fill. Neither another buffer nor a prefix may leak.
    NSData *saved = [NSData dataWithBytes:pages length:bytes];
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit fillBuffer:input range:NSMakeRange(32, 16) value:0xa3];
    [blit fillBuffer:output range:NSMakeRange(0, 16) value:0xec];
    [blit copyFromBuffer:input sourceOffset:0 toBuffer:output destinationOffset:12 * page size:16];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusError && !b->userGone);
    assert(!memcmp(pages, saved.bytes, bytes) && !memcmp(dst, want, bytes));
    // An ordinary shared destination is visible immediately, before the
    // mirrored writeback. Reject the entire segment before either blit runs.
    id<MTLBuffer> direct = [queue.device newBufferWithLength:64 options:0];
    assert(direct.contents);
    memset(direct.contents, 0xcb, 64);
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:input sourceOffset:0 toBuffer:direct destinationOffset:0 size:64];
    [blit fillBuffer:output range:NSMakeRange(12 * page, 16) value:0xad];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusError && !b->userGone);
    for (unsigned i = 0; i < 64; i++) assert(((uint8_t *)direct.contents)[i] == 0xcb);
    // A compute barrier is not a publication boundary. It must not turn
    // exact blit ranges into whole-buffer shader bindings.
    for (unsigned retry = 0; retry < 2; retry++) {
        cb = [queue commandBuffer];
        blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:input sourceOffset:0 toBuffer:direct destinationOffset:0 size:64];
        [blit endEncoding];
        id<MTLComputeCommandEncoder> barrier = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        [barrier memoryBarrierWithScope:MTLBarrierScopeBuffers];
        [barrier endEncoding];
        blit = [cb blitCommandEncoder];
        const NSUInteger off = (retry ? 11 : 12) * page;
        [blit fillBuffer:output range:NSMakeRange(off, 16) value:0xad];
        [blit endEncoding];
        if (retry) assert(!mprotect(dst + 5 * page, page, PROT_NONE));
        [cb commit];
        [cb waitUntilCompleted];
        if (retry) {
            assert(!mprotect(dst + 5 * page, page, PROT_READ | PROT_WRITE));
            assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(direct.contents, pages, 64));
            memset(want + off, 0xad, 16);
        } else {
            assert(cb.status == MTLCommandBufferStatusError);
            for (unsigned i = 0; i < 64; i++) assert(((uint8_t *)direct.contents)[i] == 0xcb);
        }
        assert(!b->userGone && !memcmp(dst, want, bytes));
    }
    assert(!mprotect(dst + 12 * page, page, PROT_READ | PROT_WRITE));
    assert(rn_sync_no_copy_range(b, NO, bytes - 1, 1));
    want[bytes - 1] = 0x39;
    assert(!memcmp(dst, want, bytes));

    // Force multiple vectors. Change the gaps after encoding to catch an
    // implementation that publishes the bounding rectangle of a vector.
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    for (unsigned i = 0; i < 1024; i++) {
        const unsigned off = (i * 113 % 1024) * 32;
        [blit copyFromBuffer:input sourceOffset:off toBuffer:output destinationOffset:32 * i size:16];
        memcpy(want + 32 * i, pages + off, 16);
        memset(dst + 32 * i + 16, i, 16);
        memset(want + 32 * i + 16, i, 16);
    }
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(dst, want, bytes));
    // Even a dense shuffled read must not bridge a whole untouched page.
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    for (unsigned i = 0; i < 64; i++) {
        const NSUInteger from = (i % 2) * 2 * page + (i / 2) * (page / 32);
        [blit copyFromBuffer:input sourceOffset:from toBuffer:output destinationOffset:i * (page / 32) size:page / 32];
        memcpy(want + i * (page / 32), pages + from, page / 32);
    }
    [blit endEncoding];
    assert(!mprotect(pages + page, page, PROT_NONE));
    [cb commit];
    [cb waitUntilCompleted];
    assert(!mprotect(pages + page, page, PROT_READ | PROT_WRITE));
    assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(dst, want, bytes));
    // Losing the source after encoding must not turn yesterday's mirror
    // into a successful copy. The next command cannot resurrect it either.
    assert(rn_range_live(pages, bytes, true));
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        cb = [queue commandBuffer];
        blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:input sourceOffset:0 toBuffer:output destinationOffset:0 size:page * 2];
        [blit endEncoding];
        if (!attempt) assert(!mprotect(pages + page, page, PROT_NONE));
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusError && a->userGone && !a->userPtr && !a.contents);
        assert(!memcmp(dst, want, bytes));
    }
    [b markCallerMemoryGone];
    assert(!munmap(pages, bytes * 2));
}

// A truncated file still has a read/write VM entry. A later inaccessible
// page must not let the first fill escape, even after a VM cache hit.
static void test_no_copy_truncated_file(id<MTLCommandQueue> queue) {
    if (rn_env_flags()->noCopyHostImport && rn_vk_supports_host_buffer_import(rn_vk_shared())) return;
    const size_t page = getpagesize(), bytes = 4 * page;
    for (int write = 1; write >= 0; write--) @autoreleasepool {
        FILE *file = tmpfile();
        assert(file && !ftruncate(fileno(file), bytes));
        uint8_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), 0);
        assert(p != MAP_FAILED);
        memset(p, 0x61, bytes);
        id<MTLBuffer> client = [queue.device newBufferWithBytesNoCopy:p length:bytes options:0 deallocator:nil];
        id<MTLBuffer> out = [queue.device newBufferWithLength:64 options:0];
        assert(client && out.contents);
        memset(out.contents, 0x53, 64);
        assert(rn_range_live(p, bytes, true));
        for (unsigned attempt = 0; attempt < 2; attempt++) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            if (write) {
                [blit fillBuffer:client range:NSMakeRange(4, 16) value:0x15];
                [blit fillBuffer:client range:NSMakeRange(3 * page, 16) value:0x38];
            } else {
                p[0] = 0x81;
                [blit copyFromBuffer:client sourceOffset:0 toBuffer:out destinationOffset:0 size:16];
                [blit copyFromBuffer:client sourceOffset:3 * page toBuffer:out destinationOffset:0 size:64];
            }
            [blit endEncoding];
            assert(!ftruncate(fileno(file), attempt ? bytes : 2 * page));
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusError);
            for (unsigned i = 0; i < 64; i++) assert(p[i] == (!write && !i ? 0x81 : 0x61) && ((uint8_t *)out.contents)[i] == 0x53);
            if (!write) assert(*(uint8_t *)rn_vk_buffer_contents(((RedNaviMTLBuffer *)client)->b) == 0x61);
            assert(((RedNaviMTLBuffer *)client)->userGone && !client.contents);
        }
        assert(!munmap(p, bytes) && !fclose(file));
    }
}

// A Vulkan import can retain pinned storage even after its caller loses the
// mapping. Stand in for those pinned pages with independent SwiftShader storage.
static void test_no_copy_import_validation(id<MTLCommandQueue> queue) {
    const NSUInteger page = getpagesize(), bytes = 2 * page;
    uint8_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(p != MAP_FAILED);
    memset(p, 0x62, bytes);
    rn_vk_buffer *pinned = rn_vk_buffer_create_initialized(rn_vk_shared(), bytes, p);
    RedNaviMTLBuffer *client = [[RedNaviMTLBuffer alloc] initWithDevice:queue.device length:bytes
        options:0 imported:pinned userPtr:p deallocator:nil];
    id<MTLBuffer> out = [queue.device newBufferWithLength:64 options:0];
    assert(client && client->userZeroCopy && out.contents);
    memset(out.contents, 0x91, 64);
    for (unsigned i = 0; i < 3; i++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        if (!i) [blit fillBuffer:(id)client range:NSMakeRange(page, 64) value:0x84];
        else [blit copyFromBuffer:(id)client sourceOffset:page toBuffer:out destinationOffset:0 size:64];
        [blit endEncoding];
        assert(!mprotect(p + page, page, i == 0 ? PROT_READ : i == 1 ? PROT_NONE : PROT_READ | PROT_WRITE));
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusError && client->userGone == (i != 0));
        for (unsigned j = 0; j < 64; j++) {
            assert(((uint8_t *)rn_vk_buffer_contents(pinned))[page + j] == 0x62);
            assert(((uint8_t *)out.contents)[j] == 0x91);
        }
    }
    assert(!munmap(p, bytes));
}

static void test_import_owner(id<MTLDevice> device) {
    const NSUInteger bytes = getpagesize();
    uint8_t *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(p != MAP_FAILED);
    for (unsigned gone = 0; gone < 2; gone++) {
        __block atomic_uint calls = 0;
        @autoreleasepool {
            rn_vk_buffer *pinned = rn_vk_buffer_create_initialized(rn_vk_shared(), bytes, p);
            __attribute__((objc_precise_lifetime)) RedNaviMTLBuffer *client =
                [[RedNaviMTLBuffer alloc] initWithDevice:device length:bytes options:0 imported:pinned
                    userPtr:p deallocator:^(void *ptr, NSUInteger n) {
                        assert(ptr == p && n == bytes);
                        atomic_fetch_add(&calls, 1);
                    }];
            assert(client && client->userZeroCopy);
            if (gone) [client markCallerMemoryGone];
            assert(!atomic_load(&calls));
        }
        // The VkBuffer owns the callback, but revocation must still cancel
        // it: the original address may already belong to somebody else.
        assert(atomic_load(&calls) == !gone);
    }
    assert(!munmap(p, bytes));
    puts("No-copy simulated import owner and revocation: PASS");
}

// The same address and protection do not prove ownership. Remap one
// page to a different offset of the same live VM object after recording.
static void test_no_copy_replaced_page(id<MTLCommandQueue> queue) {
    const size_t page = getpagesize(), bytes = 3 * page;
    for (unsigned mode = 0; mode < 4; mode++) {
        uint8_t *p = mmap(NULL, bytes + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        assert(p != MAP_FAILED);
        memset(p, 0x6a, bytes);
        memset(p + bytes, 0x9c, page);
        __block atomic_uint calls = 0;
        @autoreleasepool {
            void (^release)(void *, NSUInteger) = ^(void *ptr, NSUInteger n) { atomic_fetch_add(&calls, 1); };
            id<MTLBuffer> client;
            if (mode & 2) {
                rn_vk_buffer *pin = rn_vk_buffer_create_initialized(rn_vk_shared(), bytes, p);
                client = (id)[[RedNaviMTLBuffer alloc] initWithDevice:queue.device length:bytes options:0
                    imported:pin userPtr:p deallocator:release];
            } else {
                client = [queue.device newBufferWithBytesNoCopy:p length:bytes options:0 deallocator:release];
            }
            id<MTLBuffer> out = [queue.device newBufferWithLength:32 options:0];
            assert(client && out.contents && rn_range_live(p, bytes, true));
            memset(out.contents, 0x5f, 32);
            for (unsigned retry = 0; retry < 2; retry++) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit fillBuffer:out range:NSMakeRange(0, 16) value:0x1f];
                if (mode & 1) [blit fillBuffer:client range:NSMakeRange(page, 16) value:0x82];
                else [blit copyFromBuffer:client sourceOffset:page toBuffer:out destinationOffset:16 size:16];
                [blit endEncoding];
                if (!retry) {
                    mach_vm_address_t target = (uintptr_t)(p + page);
                    vm_prot_t cur, max;
                    assert(mach_vm_remap(mach_task_self(), &target, page, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                        mach_task_self(), (uintptr_t)(p + bytes), FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS);
                    assert(target == (uintptr_t)(p + page) && cur == (VM_PROT_READ | VM_PROT_WRITE));
                }
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusError && !client.contents);
                for (unsigned i = 0; i < 32; i++) assert(((uint8_t *)out.contents)[i] == 0x5f && p[page + i] == 0x9c);
            }
        }
        assert(!atomic_load(&calls));
        assert(!munmap(p, bytes + page));
    }
}

static void test_no_copy_indirect_range(id<MTLCommandQueue> queue) {
    const NSUInteger page = getpagesize(), length = 3 * page, offset = page - sizeof(uint32_t);
    uint8_t *memory = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(memory != MAP_FAILED);
    MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
    d.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    d.inheritPipelineState = d.inheritBuffers = YES;
    id<MTLIndirectCommandBuffer> slots = [queue.device newIndirectCommandBufferWithDescriptor:d maxCommandCount:3 options:0];
    id<MTLBuffer> buffer = [queue.device newBufferWithBytesNoCopy:memory length:length options:0 deallocator:nil];
    assert(slots && buffer);
    RedNaviMTLBuffer *client = (id)buffer;
    if (!client->userZeroCopy) {
        assert(!mprotect(memory + 2 * page, page, PROT_NONE));
        for (unsigned i = 0; i < 4; i++) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (i == 1) {
                // A preceding producer must retire before the CPU consumes the range.
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit fillBuffer:buffer range:NSMakeRange(offset, sizeof(uint32_t)) value:0];
                [blit endEncoding];
            }
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc executeCommandsInBuffer:slots indirectBuffer:buffer indirectBufferOffset:offset];
            [enc endEncoding];
            RNICBRangeRead *read = ((RedNaviMTLCommandBuffer *)cb)->records[i == 1];
            assert([read isKindOfClass:[RNICBRangeRead class]]);
            if (i < 2) {
                MTLIndirectCommandBufferExecutionRange selected = {2, 1};
                memcpy(memory + offset, &selected, sizeof(selected));
            } else if (i == 2) assert(!mprotect(memory + page, page, PROT_NONE));
            else assert(!mprotect(memory + page, page, PROT_READ | PROT_WRITE));
            const uint64_t serial = rn_vk_submitted_serial(rn_vk_shared());
            [cb commit];
            [cb waitUntilCompleted];
            if (i >= 2) {
                assert(cb.status == MTLCommandBufferStatusError && client->userGone);
                continue;
            }
            assert(cb.status == MTLCommandBufferStatusCompleted);
            assert(NSEqualRanges(read->execution->range, NSMakeRange(i ? 0 : 2, 1)));
            if (!i) assert(rn_vk_submitted_serial(rn_vk_shared()) == serial);
        }
    }
    [client markCallerMemoryGone];
    assert(!munmap(memory, length));
}

static void test_no_copy_order(id<MTLCommandQueue> queue) {
    if (!rn_async_frames_enabled()) return;
    const size_t page = getpagesize();
    uint8_t *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(p != MAP_FAILED);
    id<MTLBuffer> client = [queue.device newBufferWithBytesNoCopy:p length:page options:0
        deallocator:^(void *ptr, NSUInteger n) { assert(!munmap(ptr, n)); }];
    id<MTLBuffer> out = [queue.device newBufferWithLength:32 options:0];
    assert(client && out.contents);
    if (((RedNaviMTLBuffer *)client)->userZeroCopy) return;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:client sourceOffset:0 toBuffer:out destinationOffset:0 size:32];
    [blit endEncoding];
    // Hold a frame in the ring until the copy reaches its drain. The
    // backing must be read at execution, not at encoding or reservation.
    RNFrameResources *older = rn_frame_enter([RNFrameResources new]);
    assert(older);
    [cb commit];
    BOOL waiting = NO;
    for (unsigned i = 0; !waiting && i < 2000; i++) {
        [frameCondition lock];
        waiting = synchronousWaiters != 0;
        [frameCondition unlock];
        if (!waiting) usleep(1000);
    }
    assert(waiting && cb.status == MTLCommandBufferStatusCommitted && !*(uint8_t *)out.contents);
    // A second short command may not overtake the queued copy, even if
    // the ring drains before the worker can claim the synchronous slot.
    id<MTLCommandBuffer> later = [queue commandBuffer];
    blit = [later blitCommandEncoder];
    [blit fillBuffer:client range:NSMakeRange(0, 32) value:0x4c];
    [blit endEncoding];
    [later commit];
    assert(later.status == MTLCommandBufferStatusCommitted && !p[0]);
    memset(p, 0x97, 32);
    rn_frame_leave(older);
    [later waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted && later.status == MTLCommandBufferStatusCompleted);
    for (unsigned i = 0; i < 32; i++) assert(((uint8_t *)out.contents)[i] == 0x97 && p[i] == 0x4c);
}

static void test_lost_texture_read(id<MTLCommandQueue> queue, id<MTLTexture> texture) {
    id<MTLBuffer> out = [queue.device newBufferWithLength:64 options:0];
    assert(out.contents);
    memset(out.contents, 0x71, 64);
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(16, 1, 1) toBuffer:out destinationOffset:0
          destinationBytesPerRow:64 destinationBytesPerImage:0];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusError);
        for (unsigned i = 0; i < 64; i++) assert(((uint8_t *)out.contents)[i] == 0x71);
    }
}

static void test_no_copy_textures(id<MTLCommandQueue> queue) {
    if (rn_env_flags()->noCopyHostImport && rn_vk_supports_host_buffer_import(rn_vk_shared())) return;
    id<MTLDevice> device = queue.device;
    const size_t page = getpagesize(), bytes = 4u << 20;
    uint8_t *pages = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(pages != MAP_FAILED);
    memset(pages, 0x36, bytes);
    assert(rn_range_live(pages, bytes, true) && !mprotect(pages + bytes - page, page, PROT_NONE));
    assert(![device newBufferWithBytesNoCopy:pages length:bytes options:0 deallocator:nil]);
    assert(!mprotect(pages + bytes - page, page, PROT_READ | PROT_WRITE));

    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:1024 height:1024 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    RedNaviMTLTexture *client = rn_texture_over_bytes(device, desc, pages, bytes, 0, 4096, nil);
    assert(client && client->srcSynced && !memcmp(rn_vk_image_staging(client->img), pages, bytes));
    [client syncFromBuffer];
    memset(pages, 0x63, bytes);
    [client syncFromBuffer];
    assert(!memcmp(rn_vk_image_staging(client->img), pages, bytes));
    // A cursor-sized update can be a single changed byte outside the former
    // rotating sample. Observe it immediately, even on a stripe boundary.
    const size_t changedRows[] = {1023, 0, 255, 256, 513, 768};
    for (unsigned i = 0; i < sizeof(changedRows) / sizeof(changedRows[0]); i++) {
        pages[changedRows[i] * 4096 + 4095] ^= 0x5a;
        assert([client syncFromBuffer]);
        assert(!memcmp(rn_vk_image_staging(client->img), pages, bytes));
    }
    // Revoke a row inside a cached mapping. No worker may dereference
    // it directly, and a failed scan must leave the old plane intact.
    assert(rn_range_live(pages, bytes, true));
    const size_t bad = bytes / 2;
    assert(!mprotect(pages + bad, page, PROT_NONE));
    [client syncFromBuffer];
    assert(!client->srcRaw && !mprotect(pages + bad, page, PROT_READ | PROT_WRITE));
    assert(!memcmp(rn_vk_image_staging(client->img), pages, bytes));
    test_lost_texture_read(queue, (id)client);
    assert(!mprotect(pages, page, PROT_NONE));
    assert(!rn_texture_over_bytes(device, desc, pages, bytes, 0, 4096, nil));
    assert(!mprotect(pages, page, PROT_READ | PROT_WRITE));

    // Check an inaccessible page near the beginning as well.
    desc.width = page / 4;
    desc.height = bytes / page;
    client = rn_texture_over_bytes(device, desc, pages, bytes, 0, page, nil);
    assert(client && rn_range_live(pages, bytes, false));
    assert(!mprotect(pages + page, page, PROT_NONE));
    assert(![client syncFromBuffer] && !client->srcRaw);
    assert(!mprotect(pages + page, page, PROT_READ | PROT_WRITE));
    assert(!memcmp(rn_vk_image_staging(client->img), pages, bytes));

    id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:pages length:5 * page options:0 deallocator:nil];
    desc.width = 16;
    desc.height = 3;
    id<MTLTexture> linear = [buffer newTextureWithDescriptor:desc offset:0 bytesPerRow:2 * page];
    assert(linear);
    uint8_t patch[3 * 64], result[sizeof(patch)];
    memset(patch, 0x48, sizeof(patch));
    const MTLRegion rect = MTLRegionMake2D(0, 0, 16, 3);
    assert(rn_range_live(pages, 5 * page, true));
    assert(!mprotect(pages + page, page, PROT_NONE)); // padding only
    [linear getBytes:result bytesPerRow:64 fromRegion:rect mipmapLevel:0];
    for (size_t i = 0; i < sizeof(result); i++) assert(result[i] == 0x63);
    assert(!mprotect(pages + 4 * page, page, PROT_READ));
    [linear replaceRegion:rect mipmapLevel:0 withBytes:patch bytesPerRow:64];
    for (size_t y = 0; y < 3; y++) assert(pages[y * 2 * page] == 0x63);
    assert(!mprotect(pages + 4 * page, page, PROT_READ | PROT_WRITE));
    [linear replaceRegion:rect mipmapLevel:0 withBytes:patch bytesPerRow:64];
    assert(!mprotect(pages + page, page, PROT_READ | PROT_WRITE));
    for (size_t i = 0; i < 5 * page; i++) assert(pages[i] == (i % (2 * page) < 64 ? 0x48 : 0x63));
    pages[2 * page + 4] = 0x82;
    patch[68] = 0x82;
    [linear getBytes:result bytesPerRow:64 fromRegion:rect mipmapLevel:0];
    assert(!memcmp(result, patch, sizeof(patch)));
    // Copy down one row inside the same backing buffer. The second source
    // row must be captured before the first destination row replaces it.
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:buffer sourceOffset:0 sourceBytesPerRow:2 * page sourceBytesPerImage:0
                  sourceSize:MTLSizeMake(16, 2, 1) toTexture:linear destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 1, 0)];
        [blit endEncoding];
        if (!attempt) assert(!mprotect(pages + 4 * page, page, PROT_READ));
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.status == (attempt ? MTLCommandBufferStatusCompleted : MTLCommandBufferStatusError));
        if (!attempt) assert(!mprotect(pages + 4 * page, page, PROT_READ | PROT_WRITE));
        else memmove(patch + 64, patch, 128);
        for (unsigned i = 0; i < 3; i++) assert(!memcmp(pages + i * 2 * page, patch + i * 64, 64));
    }
    // A view and the backing buffer alias, even with an intervening guard
    // page. Later reads in this segment must see the earlier fills and copies.
    id<MTLTexture> view = [linear newTextureViewWithPixelFormat:desc.pixelFormat];
    id<MTLBuffer> readback = [device newBufferWithLength:sizeof(result) options:0];
    assert(view && readback.contents);
    assert(!mprotect(pages + page, page, PROT_NONE));
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit fillBuffer:buffer range:NSMakeRange(4, 12) value:0xee];
    [blit copyFromTexture:view sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(1, 0, 0)
              sourceSize:MTLSizeMake(3, 1, 1) toTexture:linear destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(3, 1, 0)];
    [blit copyFromTexture:linear sourceSlice:0 sourceLevel:0 sourceOrigin:rect.origin sourceSize:rect.size
                 toBuffer:readback destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:0];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(!mprotect(pages + page, page, PROT_READ | PROT_WRITE));
    memset(patch + 4, 0xee, 12);
    memset(patch + 64 + 12, 0xee, 12);
    assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(readback.contents, patch, sizeof(patch)));
    for (unsigned i = 0; i < 3; i++) assert(!memcmp(pages + i * 2 * page, patch + i * 64, 64));
    uint32_t green = 0xff00ff00;
    [view replaceRegion:MTLRegionMake2D(2, 2, 1, 1) mipmapLevel:0 withBytes:&green bytesPerRow:4];
    assert(!memcmp(pages + 4 * page + 8, &green, 4));
    assert(rn_range_live(pages, 5 * page, false));
    assert(!mprotect(pages + 4 * page, page, PROT_NONE));
    test_lost_texture_read(queue, linear);
    assert(!munmap(pages, bytes));
    memset(result, 0x4a, sizeof(result));
    [linear getBytes:result bytesPerRow:64 fromRegion:rect mipmapLevel:0];
    assert(((RedNaviMTLBuffer *)buffer)->userGone && !buffer.contents);
    for (size_t i = 0; i < sizeof(result); i++) assert(result[i] == 0x4a);
}

static void test_no_copy_image_blits(id<MTLCommandQueue> queue) {
    if (rn_env_flags()->noCopyHostImport && rn_vk_supports_host_buffer_import(rn_vk_shared())) return;
    const NSUInteger page = getpagesize(), length = 12 * page, pitch = 2 * page, plane = 6 * page;
    const MTLSize size = MTLSizeMake(32, 2, 2);
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:size.width height:size.height mipmapped:NO];
    desc.textureType = MTLTextureType3D;
    desc.depth = size.depth;
    id<MTLTexture> texture = [queue.device newTextureWithDescriptor:desc];
    uint8_t *src = mmap(NULL, 2 * length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(src != MAP_FAILED && texture);
    uint8_t *dst = src + length;
    id<MTLBuffer> input = [queue.device newBufferWithBytesNoCopy:src length:length options:0 deallocator:nil];
    id<MTLBuffer> output = [queue.device newBufferWithBytesNoCopy:dst length:length options:0 deallocator:nil];
    assert(input && output);
    for (NSUInteger off = 4; off <= 5; off++) {
        // Exercise both a direct copy and repacking. Padding pages are not
        // part of either access, and the source is not a writeback target.
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:input sourceOffset:off sourceBytesPerRow:pitch sourceBytesPerImage:plane sourceSize:size
                   toTexture:texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
                     toBuffer:output destinationOffset:off + 8 destinationBytesPerRow:pitch destinationBytesPerImage:plane];
        [blit endEncoding];
        NSMutableData *expected = [NSMutableData dataWithLength:length];
        memset(dst, 0x35, length);
        memset(expected.mutableBytes, 0x35, length);
        for (NSUInteger z = 0; z < size.depth; z++) for (NSUInteger y = 0; y < size.height; y++) {
            const NSUInteger pos = off + z * plane + y * pitch;
            memset(src + pos, (int)(off + 10 * z + y), 128);
            memcpy((uint8_t *)expected.mutableBytes + pos + 8, src + pos, 128);
        }
        assert(!mprotect(src, length, PROT_READ));
        assert(!mprotect(src + page, page, PROT_NONE) && !mprotect(dst + 4 * page, page, PROT_NONE));
        const long readOnly = atomic_load(&g_nocopy_ro);
        [cb commit];
        [cb waitUntilCompleted];
        assert(!mprotect(src, 2 * length, PROT_READ | PROT_WRITE));
        assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(dst, expected.bytes, length));
        assert(atomic_load(&g_nocopy_ro) == readOnly);
    }
    [(RedNaviMTLBuffer *)input markCallerMemoryGone];
    [(RedNaviMTLBuffer *)output markCallerMemoryGone];
    assert(!munmap(src, 2 * length));
}

static void test_image_blit_boundaries(id<MTLCommandQueue> queue) {
    enum { w = 256, h = 257, row = w * 4, bytes = row * h };
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:w height:h mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    id<MTLBuffer> input = [queue.device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    uint8_t *src = input.contents;
    assert(src);
    for (unsigned i = 0; i < bytes; i++) src[i] = (uint8_t)(i * 13 + (i >> 9));
    const MTLRegion full = MTLRegionMake2D(0, 0, w, h);
    for (unsigned partial = 0; partial <= 1; partial++) @autoreleasepool {
        const MTLRegion r = partial ? MTLRegionMake2D(13, 17, 220, 210) : full;
        const NSUInteger offset = r.origin.y * row + r.origin.x * 4;
        const NSUInteger pitch = row + partial * 64, head = partial * 8;
        const NSUInteger length = head + (h - 1) * pitch + row + partial * 3;
        id<MTLTexture> first = [queue.device newTextureWithDescriptor:desc];
        id<MTLTexture> second = [queue.device newTextureWithDescriptor:desc];
        id<MTLBuffer> local = [queue.device newBufferWithLength:length options:MTLResourceStorageModePrivate];
        id<MTLBuffer> out = [queue.device newBufferWithLength:length options:MTLResourceStorageModeShared];
        assert(first && second && local && out.contents);
        NSMutableData *pixels = [NSMutableData dataWithLength:bytes];
        uint8_t *want = pixels.mutableBytes;
        memset(want, 0x46, bytes);
        [first replaceRegion:full mipmapLevel:0 withBytes:want bytesPerRow:row];
        memset(want, 0x97, bytes);
        [second replaceRegion:full mipmapLevel:0 withBytes:want bytesPerRow:row];
        for (NSUInteger y = 0; y < r.size.height; y++)
            memcpy(want + offset + y * row, src + offset + y * row, r.size.width * 4);
        NSMutableData *padded = [NSMutableData dataWithLength:length];
        for (NSUInteger y = 0; y < h; y++)
            memcpy((uint8_t *)padded.mutableBytes + head + y * pitch, want + y * row, row);
        memset(out.contents, 0xab, length);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromBuffer:input sourceOffset:offset sourceBytesPerRow:row sourceBytesPerImage:bytes sourceSize:r.size
                   toTexture:first destinationSlice:0 destinationLevel:0 destinationOrigin:r.origin];
        [blit copyFromTexture:first sourceSlice:0 sourceLevel:0 sourceOrigin:r.origin sourceSize:r.size
                    toTexture:second destinationSlice:0 destinationLevel:0 destinationOrigin:r.origin];
        [blit copyFromTexture:second sourceSlice:0 sourceLevel:0 sourceOrigin:full.origin sourceSize:full.size
                     toBuffer:local destinationOffset:head destinationBytesPerRow:pitch destinationBytesPerImage:0];
        [blit copyFromBuffer:local sourceOffset:0 toBuffer:out destinationOffset:0 size:length];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(out.contents, padded.bytes, length));
        [second getBytes:out.contents bytesPerRow:row fromRegion:full mipmapLevel:0];
        assert(!memcmp(out.contents, want, bytes));
        [first getBytes:out.contents bytesPerRow:row fromRegion:full mipmapLevel:0];
        for (NSUInteger y = 0; y < h; y++) for (NSUInteger x = 0; x < row; x++) {
            const BOOL changed = y >= r.origin.y && y < r.origin.y + r.size.height &&
                x / 4 >= r.origin.x && x / 4 < r.origin.x + r.size.width;
            assert(((uint8_t *)out.contents)[y * row + x] == (changed ? src[y * row + x] : 0x46));
        }
    }
}

static void test_buffer_blit_runs(id<MTLDevice> device) {
    enum { bytes = 8192, count = 2 * RN_VK_BUFFER_COPY_REGIONS + 5 };
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> src = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> snapshot = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLEvent> signal = [device newEvent];
    uint8_t *input = src.contents, expected[bytes], saved[bytes];
    assert(queue && input && dst.contents && snapshot.contents && signal);
    @autoreleasepool { test_managed_no_copy(queue); }
    @autoreleasepool { test_buffer_initial_contents(queue); }
    @autoreleasepool { test_managed_upload_retry(device); }
    @autoreleasepool { test_no_copy_lifetime(queue); }
    @autoreleasepool { test_no_copy_order(queue); }
    @autoreleasepool { test_import_owner(device); }
    @autoreleasepool { test_no_copy_indirect_range(queue); }
    @autoreleasepool { test_no_copy_replaced_page(queue); }
    @autoreleasepool { test_no_copy_textures(queue); }
    @autoreleasepool { test_no_copy_ranges(queue); }
    @autoreleasepool { test_no_copy_truncated_file(queue); }
    @autoreleasepool { test_no_copy_import_validation(queue); }
    @autoreleasepool { test_no_copy_image_blits(queue); }
    @autoreleasepool { test_image_blit_boundaries(queue); }
    for (unsigned i = 0; i < bytes; i++) input[i] = (uint8_t)(i * 37 + (i >> 6));
    memset(dst.contents, 0xa5, bytes);
    memset(expected, 0xa5, bytes);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (unsigned i = 0; i < count; i++) {
        [blit copyFromBuffer:src sourceOffset:i * 8 toBuffer:dst destinationOffset:16 + i * 8 size:8];
        memcpy(expected + 16 + i * 8, input + i * 8, 8);
    }
    for (unsigned i = 0; i < count; i++) {
        const unsigned from = (i * 137 % 103) * 16, to = 2048 + i * 32, n = 4 + (i % 4) * 4;
        [blit copyFromBuffer:src sourceOffset:from toBuffer:dst destinationOffset:to size:n];
        memcpy(expected + to, input + from, n);
    }
    [blit copyFromBuffer:src sourceOffset:64 toBuffer:dst destinationOffset:2048 size:16];
    memcpy(expected + 2048, input + 64, 16);
    [blit copyFromBuffer:dst sourceOffset:0 toBuffer:snapshot destinationOffset:0 size:bytes];
    memcpy(saved, expected, bytes);
    // Each self-copy consumes the preceding result. One large memmove is wrong.
    for (unsigned i = 0; i < 8; i++) {
        [blit copyFromBuffer:dst sourceOffset:16 + 4 * i toBuffer:dst destinationOffset:20 + 4 * i size:4];
        memcpy(expected + 20 + 4 * i, expected + 16 + 4 * i, 4);
    }
    for (unsigned i = 0; i < 16; i++) {
        [blit fillBuffer:dst range:NSMakeRange(128 + i * 8, 8) value:i / 4];
        memset(expected + 128 + i * 8, i / 4, 8);
    }
    [blit copyFromBuffer:src sourceOffset:4 toBuffer:dst destinationOffset:bytes - 16 size:4];
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:bytes - 4 size:4];
    memcpy(expected + bytes - 16, input + 4, 4);
    memcpy(expected + bytes - 4, input, 4);
    [blit endEncoding];
    [cb encodeSignalEvent:signal value:1];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted && [(RedNaviMTLSharedEvent *)signal signaledValue] == 1);
    assert(!memcmp(snapshot.contents, saved, bytes) && !memcmp(dst.contents, expected, bytes));

    // Keep the odd-byte scratch alive through submission and retirement.
    // The second command exercises both directions of the memmove fallback.
    id<MTLBuffer> odd = [device newBufferWithLength:31 options:MTLResourceStorageModeShared];
    uint8_t want[31];
    memset(want, 0x49, sizeof(want));
    memset(want + 7, 0x5e, 15);
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit fillBuffer:odd range:NSMakeRange(0, 31) value:0x49];
    [blit fillBuffer:odd range:NSMakeRange(7, 15) value:0x5e];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(odd.contents, want, sizeof(want)));
    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:dst sourceOffset:16 toBuffer:dst destinationOffset:20 size:128];
    [blit copyFromBuffer:dst sourceOffset:36 toBuffer:dst destinationOffset:8 size:144];
    memmove(expected + 20, expected + 16, 128);
    memmove(expected + 8, expected + 36, 144);
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted && !memcmp(dst.contents, expected, bytes));

    cb = [queue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:bytes - 8 size:4];
    [blit copyFromBuffer:src sourceOffset:8 toBuffer:dst destinationOffset:bytes - 4 size:4];
    [blit copyFromBuffer:src sourceOffset:12 toBuffer:dst destinationOffset:bytes size:4];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusError);
    puts("Buffer blits: adjacent, gapped, overlapping writes, self-copy chain, signal, guards and invalid tail: PASS");
}

static int video_device_main(const char *dir) {
    if (!offscreen_test_radv_dir(dir)) return 2;
    rn_vk_probe_info probe;
    char error[256] = "";
    if (rn_vk_probe(dir, &probe, error, sizeof(error)) || !probe.video_codec_ops) {
        fprintf(stderr, "video-device: no physical decode capability (%s)\n", error);
        return 1;
    }
    rn_vk *vk = rn_vk_open(dir, error, sizeof(error));
    if (!vk) {
        fprintf(stderr, "video-device: device open failed (%s)\n", error);
        return 1;
    }
    rn_vk_video_device_info service;
    const BOOL created = rn_vk_get_video_device_info(vk, &service) != 0;
    const BOOL permitted = rn_vk_video_client_allowed() != 0;
    const BOOL ok = created == permitted && (!created || service.video_codec_ops == probe.video_codec_ops);
    printf("video-device: physical=0x%x permitted=%d ready=%d negotiated=0x%x\n",
        probe.video_codec_ops, permitted, created, created ? service.video_codec_ops : 0);
    rn_vk_close(vk);
    return ok ? 0 : 1;
}

static void test_surface_seed_validation(RedNaviMTLTexture *t) {
    IOSurfaceRef s = t->surf;
    for (unsigned i = 0; i < RN_SEED_WARMUP; i++) assert([t syncFromSurface]);
    assert(!rn_vk_image_has_host_upload(t->img));
    rn_seed_audit audit;
    rn_seed_audit_take(&audit);
    const uint32_t prior = IOSurfaceGetSeed(s);
    assert(!IOSurfaceLock(s, 0, NULL) && !IOSurfaceUnlock(s, 0, NULL));
    assert(IOSurfaceGetSeed(s) != prior);
    atomic_store(&t->seedSample, 1);
    for (unsigned i = 0; i < 9; i++) assert([t syncFromSurface]);
    rn_seed_audit_take(&audit);
    assert(audit.compared == 1 && audit.seed_moved == 1 && !audit.changed_wo_seed);
    assert(!rn_vk_image_has_host_upload(t->img));

    // A failed periodic audit must not spend the sample and let a retry skip
    // the check, even if the writer did not advance the seed.
    const uint32_t seed = IOSurfaceGetSeed(s);
    uint8_t *base = IOSurfaceGetBaseAddress(s);
    for (unsigned i = 0; i < 2; i++) {
        for (unsigned j = 0; j < RN_SEED_WARMUP; j++) assert([t syncFromSurface]);
        base[0] ^= 1;
        atomic_store(&t->seedSample, 0);
        failSurfaceLock = s;
        if (i) {
            RNDispatch *read = [RNDispatch new];
            read->pso = [RedNaviMTLComputePipelineState new];
            read->pso->nbind = 1;
            read->pso->kind[0] = RN_VK_SAMPLED_IMAGE;
            read->texs[0] = t;
            assert(!rn_import_segment(@[read], 0, nil));
        } else assert(![t syncFromSurface]);
        failSurfaceLock = NULL;
        assert(!t->surfSeedValid && !rn_vk_image_surface_seed(t->img, NULL, NULL, NULL));
        assert(IOSurfaceGetSeed(s) == seed && [t syncFromSurface]);
        assert(*(uint8_t *)rn_vk_image_staging(t->img) == base[0]);
    }

    // Simulate a failed host import and a failed unlock after completion
    // without requiring SwiftShader to import host pointers.
    for (unsigned done = 0; done < 2; done++) {
        RNDmaImport dma = {0};
        assert(!IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL));
        assert(rn_append_dma_import(&dma, 1, (RNDmaEntry){.texture = t, .seed = seed}, (rn_vk_host_copy){0}, 0));
        if (done) failSurfaceUnlock = s;
        assert(rn_finish_dma_import(&dma, done) == !done);
        failSurfaceUnlock = NULL;
        assert(!t->surfSeedValid && !rn_vk_image_surface_seed(t->img, NULL, NULL, NULL));
        assert(!rn_vk_image_host_imported(t->img) && [t syncFromSurface]);
    }
    puts("IOSurface seed-only change, warm readers and failed direct/segment/DMA audits: PASS");
}

static void test_surface_retry(RedNaviMTLTexture *t) {
    IOSurfaceRef s = t->surf;
    const size_t pitch = t->surfPitch, row = t->w * 4;
    assert(pitch > row && [t syncFromSurface]);
    const MTLRegion pixel = MTLRegionMake2D(1, 0, 1, 1);
    for (unsigned fault = 0; fault < 3; fault++) {
        const uint32_t marker = 0xffabcdefu - fault;
        uint32_t *staging = rn_vk_image_staging(t->img);
        assert(staging && rn_vk_image_mirror_valid(t->img));
        staging[1] = marker;
        rn_vk_surface_host_wrote_rect(t->img, 1, 0, 1, 1);
        if (fault == 0) failSurfaceLock = s;
        if (fault == 1) failSurfaceUnlock = s;
        if (fault == 2) t->surfPitch = row - 1;
        assert(![t writeSurfaceRegion:pixel replacingWith:NULL bytesPerRow:0]);
        failSurfaceLock = failSurfaceUnlock = NULL;
        t->surfPitch = pitch;
        assert(!t->surfSeedValid && !rn_vk_image_surface_seed(t->img, NULL, NULL, NULL));
        assert(!rn_vk_image_mirror_valid(t->img) && !rn_vk_image_gpu_seed_matches(t->img, IOSurfaceGetSeed(s)));
        assert(rn_vk_image_has_host_upload(t->img) && [t syncToSurface]);
        assert(t->surfSeedValid && t->surfSeed == IOSurfaceGetSeed(s));

        // A failed read must not acknowledge the external writer's seed.
        assert(!IOSurfaceLock(s, 0, NULL));
        uint8_t *base = IOSurfaceGetBaseAddress(s);
        assert(((uint32_t *)base)[1] == marker && base[row] == 0xa5);
        const size_t y = t->h - 1;
        base[y * pitch + row - 1] = (uint8_t)(fault + 1);
        assert(!IOSurfaceUnlock(s, 0, NULL));
        if (fault == 0) failSurfaceLock = s;
        if (fault == 1) failSurfaceUnlock = s;
        if (fault == 2) t->surfPitch = row - 1;
        assert(![t syncFromSurface] && (!t->surfSeedValid || t->surfSeed != IOSurfaceGetSeed(s)));
        failSurfaceLock = failSurfaceUnlock = NULL;
        t->surfPitch = pitch;
        assert([t syncFromSurface] && t->surfSeedValid && t->surfSeed == IOSurfaceGetSeed(s));
        assert(rn_vk_image_mirror_valid(t->img) && rn_vk_image_host_copy_current(t->img));
        const uint8_t *updated = rn_vk_image_staging(t->img);
        assert(updated[y * row + row - 1] == fault + 1 && ((const uint32_t *)updated)[1] == marker);
    }
    puts("IOSurface lock, unlock and invalid pitch: retry preserved external edits and pending writes: PASS");
}

static void test_surface_patch_reader(RedNaviMTLTexture *t) {
    IOSurfaceRef s = t->surf;
    const size_t pitch = t->surfPitch, row = t->w * 4;
    for (unsigned i = 0; i < RN_SEED_WARMUP; i++) assert([t syncFromSurface]);
    const MTLRegion tile = MTLRegionMake2D(1, 1, 2, 2);
    const uint32_t pixels[2][3] = {{11, 12, 0xdead}, {21, 22, 0xbeef}};
    const uint32_t before = IOSurfaceGetSeed(s);
    [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:7];
    [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:NSUIntegerMax];
    assert(IOSurfaceGetSeed(s) == before);

    for (unsigned i = 0; i < 2; i++) {
        assert(!IOSurfaceLock(s, 0, NULL));
        uint8_t *base = IOSurfaceGetBaseAddress(s);
        if (i) assert(!memcmp(base + pitch + 4, pixels[0], 8));
        *(uint32_t *)(base + (i + 1) * pitch) = 100 + i;
        assert(!IOSurfaceUnlock(s, 0, NULL));
        [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof(pixels[0])];
        assert(!t->surfSeedValid && !rn_vk_image_surface_seed(t->img, NULL, NULL, NULL));
        assert(rn_vk_image_has_host_upload(t->img));
    }
    assert(!IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL));
    const uint8_t *base = IOSurfaceGetBaseAddress(s);
    assert(!memcmp(base + pitch * 2 + 4, pixels[1], 8) && base[pitch * 2 + row] == 0xa5);
    assert(!IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL));
    failSurfaceLock = s;
    assert(![t syncFromSurface] && rn_vk_image_has_host_upload(t->img));
    failSurfaceLock = NULL;
    uint32_t read[2][3] = {0};
    const uint32_t expected[2][3] = {{100, 11, 12}, {101, 21, 22}};
    [t getBytes:read bytesPerRow:sizeof(read[0]) fromRegion:MTLRegionMake2D(0, 1, 3, 2) mipmapLevel:0];
    assert(!memcmp(read, expected, sizeof(read)));
    unsigned clean = 0;
    assert(t->surfSeedValid && t->surfSeed == IOSurfaceGetSeed(s));
    assert(rn_vk_image_surface_seed(t->img, NULL, NULL, &clean) && clean >= RN_SEED_WARMUP);

    rn_seed_audit audit;
    rn_seed_audit_take(&audit);
    atomic_store(&t->seedSample, 1);
    for (unsigned batch = 0; batch < 8; batch++) {
        assert(!IOSurfaceLock(s, 0, NULL));
        *(uint32_t *)IOSurfaceGetBaseAddress(s) = 110 + batch;
        assert(!IOSurfaceUnlock(s, 0, NULL));
        [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof(pixels[0])];
        assert(!t->surfSeedValid && rn_vk_image_surface_merge_pending(t->img));
        for (unsigned i = 0; i < 8; i++) {
            uint32_t seen = 0;
            [t getBytes:&seen bytesPerRow:4 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
            assert(seen == 110 + batch && t->surfSeedValid && !rn_vk_image_surface_merge_pending(t->img));
        }
    }
    rn_seed_audit_take(&audit);
    assert(audit.compared == 8 && audit.seed_moved == 8 && !audit.changed_wo_seed);

    // An explicit re-publication must not copy an older, untouched pixel back.
    assert(!IOSurfaceLock(s, 0, NULL));
    *(uint32_t *)IOSurfaceGetBaseAddress(s) = 123;
    assert(!IOSurfaceUnlock(s, 0, NULL));
    [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof(pixels[0])];
    assert([t syncToSurface] && !IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL));
    assert(*(const uint32_t *)IOSurfaceGetBaseAddress(s) == 123);
    assert(!IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL));

    // Losing the diff baseline is not permission to publish stale neighbours.
    // Exercise a failed second tile as well as a failed first reader.
    for (unsigned fault = 0; fault < 4; fault++) {
        for (unsigned i = 0; i < RN_SEED_WARMUP; i++) assert([t syncFromSurface]);
        const uint32_t external = 200 + fault;
        assert(!IOSurfaceLock(s, 0, NULL));
        *(uint32_t *)IOSurfaceGetBaseAddress(s) = external;
        assert(!IOSurfaceUnlock(s, 0, NULL));
        [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof(pixels[0])];
        assert(!t->surfSeedValid);
        if (fault == 0) failSurfaceLock = s;
        if (fault == 1 || fault == 2) failSurfaceUnlock = s;
        if (fault == 3) t->surfPitch = row - 1;
        if (fault < 2) [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof(pixels[0])];
        else assert(![t syncFromSurface]);
        failSurfaceLock = failSurfaceUnlock = NULL;
        t->surfPitch = pitch;
        assert(!t->surfSeedValid && !rn_vk_image_mirror_valid(t->img));
        assert([t syncToSurface] && !IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL));
        base = IOSurfaceGetBaseAddress(s);
        assert(*(const uint32_t *)base == external && !memcmp(base + pitch + 4, pixels[0], 8));
        assert(base[pitch + row] == 0xa5);
        assert(!IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL));
    }

    // A GPU handle can be consumed without a subsequent direct texture bind.
    for (unsigned i = 0; i < RN_SEED_WARMUP; i++) assert([t syncFromSurface]);
    for (unsigned i = 0; i < 2; i++) {
        assert(!IOSurfaceLock(s, 0, NULL));
        *(uint32_t *)IOSurfaceGetBaseAddress(s) = 300 + i;
        assert(!IOSurfaceUnlock(s, 0, NULL));
        [t replaceRegion:tile mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof(pixels[0])];
        if (!i) {
            assert(!t->surfSeedValid);
            (void)[t gpuResourceID];
        }
        assert(t->surfSeedValid && *(uint32_t *)rn_vk_image_staging(t->img) == 300 + i);
    }
    puts("IOSurface interleaved patches: immediate publication, first read, warmup, failure recovery and handle exposure: PASS");
}

static void test_surface_full_replacement(RedNaviMTLTexture *t) {
    IOSurfaceRef s = t->surf;
    const size_t pitch = t->surfPitch, row = t->w * 4, rows = t->h;
    assert(pitch > row && row * rows >= (4u << 20));
    NSMutableData *snapshot = [NSMutableData dataWithLength:row * rows];
    uint8_t *input = snapshot.mutableBytes;
    for (size_t i = 0; i < snapshot.length; i++) input[i] = (uint8_t)(i * 17 + (i >> 10));
    for (unsigned alias = 0; alias < 3; alias++) {
        const uint8_t *source = input;
        mach_vm_address_t remap = 0;
        if (alias) {
            // Interpret the padded output of the first replacement as packed
            // input. A streaming overwrite would clobber a later source row.
            assert(!IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL));
            source = IOSurfaceGetBaseAddress(s);
            if (alias == 2) {
                // Another address in this process can map the very same pages.
                vm_prot_t cur = VM_PROT_READ, max = VM_PROT_READ;
                assert(mach_vm_remap(mach_task_self(), &remap, IOSurfaceGetAllocSize(s), 0, VM_FLAGS_ANYWHERE,
                    mach_task_self(), (uintptr_t)source, FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS);
                assert(remap != (uintptr_t)source);
                source = (const uint8_t *)remap;
            }
            source += 4;
            memcpy(input, source, snapshot.length);
            assert(!IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL));
        }
        [t replaceRegion:MTLRegionMake2D(0, 0, t->w, rows) mipmapLevel:0 withBytes:source bytesPerRow:row];
        if (remap) assert(mach_vm_deallocate(mach_task_self(), remap, IOSurfaceGetAllocSize(s)) == KERN_SUCCESS);
        assert(t->surfSeedValid && t->surfSeed == IOSurfaceGetSeed(s));
        assert(rn_vk_image_has_host_upload(t->img) && !memcmp(rn_vk_image_staging(t->img), input, snapshot.length));
        assert(!IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL));
        const uint8_t *base = IOSurfaceGetBaseAddress(s);
        for (size_t y = 0; y < rows; y++) {
            assert(!memcmp(base + y * pitch, input + y * row, row));
            for (size_t x = row; x < pitch; x++) assert(base[y * pitch + x] == 0xa5);
        }
        assert(!IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL));
    }
    puts("IOSurface dense replacement: disjoint, overlapping and remapped input, partial last block and row padding: PASS");
}

static RedNaviMTLRenderPipelineState *test_color_pipeline(id<MTLDevice> device) {
    RedNaviMTLRenderPipelineState *pso = [RedNaviMTLRenderPipelineState new];
    pso->dev = device;
    pso->spv[0] = [NSData dataWithBytes:draw_vert_spv length:sizeof(draw_vert_spv)];
    pso->spv[1] = [NSData dataWithBytes:rn_mtl_color_frag_spv length:sizeof(rn_mtl_color_frag_spv)];
    pso->nt = pso->samples = 1;
    pso->tfmt[0] = RN_VK_BGRA8;
    pso->blend[0].write_mask = 15;
    pso->n[1] = 3;
    for (unsigned i = 0; i < 3; i++) {
        pso->kind[1][i] = i == 2 ? RN_VK_BUFFER : RN_VK_SAMPLED_IMAGE;
        pso->mi[1][i] = i;
        pso->count[1][i] = 1;
        pso->binds[1][i] = (rn_vk_binding){.binding = i, .metal_index = i, .kind = pso->kind[1][i], .count = 1};
    }
    return pso;
}

// Feed the same overlapping-read shader as --caret-damage through the Metal
// encoder, including its indexed draw, pass splitting and IOSurface handoff.
// Seed the PSO with fixture SPIR-V so this test needs no AIR translator.
static void test_caret_surface(id<MTLDevice> device) {
    enum { width = 720, height = 136, row = width * 4, pitch = row + 64, edge = 13 };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
        (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    assert(surface && IOSurfaceGetBytesPerRow(surface) == pitch && !IOSurfaceLock(surface, 0, NULL));
    memset(IOSurfaceGetBaseAddress(surface), 0xa5, pitch * height);
    assert(!IOSurfaceUnlock(surface, 0, NULL));
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:width height:height mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [device newTextureWithDescriptor:td iosurface:surface plane:0];
    id<MTLTexture> reader = [device newTextureWithDescriptor:td iosurface:surface plane:0];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    const uint16_t indices[] = {0, 1, 2};
    id<MTLBuffer> ib = [device newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
    assert(tex && reader && tex != reader && ib && queue);
    RedNaviMTLRenderPipelineState *pso = test_color_pipeline(device);
    const float params[12] = {0, edge, 0, 1.f / 255.f, 1, 1, 0, 1};
    for (int mode = 0; mode < 3; mode++) @autoreleasepool {
        const int count = mode ? 3 : 1, background = 179;
        id<MTLCommandBuffer> cb = clearFrame(queue, tex, MTLClearColorMake(background / 255., background / 255., background / 255., 1));
        [cb commit]; [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusCompleted);
        cb = [queue commandBuffer];
        for (int d = 0; d < count;) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = tex;
            rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            assert(enc);
            [enc setRenderPipelineState:(id)pso];
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentTexture:tex atIndex:1];
            [enc setFragmentBytes:params length:sizeof(params) atIndex:2];
            [enc setViewport:(MTLViewport){0, -3 * height, 4 * width, 4 * height, 0, 1}];
            [enc setScissorRect:(MTLScissorRect){53, 9, 170, 41}];
            const int end = mode == 2 && !d ? 1 : count;
            for (; d < end; d++)
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusCompleted);
        uint32_t seen = 0;
        [reader getBytes:&seen bytesPerRow:4 fromRegion:MTLRegionMake2D(106, 18, 1, 1) mipmapLevel:0];
        assert(!IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL));
        const uint8_t *base = IOSurfaceGetBaseAddress(surface);
        for (int y = 0; y < height; y++) {
            const uint32_t *pixels = (const uint32_t *)(base + y * pitch);
            for (int x = 0; x < width; x++) {
                int value = background, sx = x, sy = y;
                for (int d = 0; d < count && sx >= 53 && sx < 223 && sy >= 9 && sy < 50; d++) {
                    value -= edge;
                    sx /= 2;
                    sy /= 2;
                }
                const uint32_t expected = 0xff000000u | value * 0x010101u;
                if (pixels[x] != expected) fprintf(stderr, "Metal feedback mode %d (%d,%d) got %08x expected %08x\n", mode, x, y, pixels[x], expected);
                assert(pixels[x] == expected);
                if (x == 106 && y == 18) assert(seen == expected);
            }
            for (int x = row; x < pitch; x++) assert(base[y * pitch + x] == 0xa5);
        }
        assert(!IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL));
    }
    CFRelease(surface);
    puts("Metal feedback: indexed LOAD draws, split encoders, second IOSurface wrapper and padding: PASS");
}

// The CPU ICD cannot import an IOSurface. A cold write-only target must
// publish its pixels in the render submission, not a second host-sync batch.
static void test_surface_writeback(id<MTLDevice> device, rn_vk *vk) {
    enum { width = 1025, height = 1027, row = width * 4, pitch = 4160 };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(width),
        (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
        (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    assert(surface && IOSurfaceGetBytesPerRow(surface) == pitch && !IOSurfaceLock(surface, 0, NULL));
    memset(IOSurfaceGetBaseAddress(surface), 0xa5, pitch * height);
    uint32_t seed = 0;
    assert(!IOSurfaceUnlock(surface, 0, &seed));
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:width height:height mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    id<MTLCommandBuffer> cb = clearFrame([device newCommandQueue], texture, MTLClearColorMake(1, 0, 0, 1));
    assert(texture && cb);
    const uint64_t before = rn_vk_submitted_serial(vk);
    [cb commit];
    [cb waitUntilCompleted];
    assert(cb.status == MTLCommandBufferStatusCompleted && rn_vk_submitted_serial(vk) == before + 1);
    assert(IOSurfaceGetSeed(surface) != seed && !IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL));
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    for (size_t y = 0; y < height; y++) {
        const uint32_t *pixels = (const uint32_t *)(base + y * pitch);
        for (size_t x = 0; x < width; x++) assert(pixels[x] == 0xffff0000u);
        for (size_t x = row; x < pitch; x++) assert(base[y * pitch + x] == 0xa5);
    }
    assert(!IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL));
    // A former compositor input is now a normal render target. Two failed
    // probes put it in DCN backoff: there is no lease and no GPU handoff.
    // A second wrapper must see the clear, not the preceding red frame.
    RedNaviMTLTexture *writer = (RedNaviMTLTexture *)texture;
    id<MTLTexture> reader = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    assert(reader && reader != texture);
    const MTLRegion pixel = MTLRegionMake2D(17, 23, 1, 1);
    uint32_t seen = 0;
    [reader getBytes:&seen bytesPerRow:4 fromRegion:pixel mipmapLevel:0];
    assert(seen == 0xffff0000u);
    rn_vk_image_set_scanout_source(writer->img);
    rn_note_scanout_probe_result(writer, kIOReturnNotFound);
    rn_note_scanout_probe_result(writer, kIOReturnNotFound);
    const unsigned backoff = writer->scanoutSkipRemaining;
    assert(backoff > 0);
    const uint32_t oldSeed = IOSurfaceGetSeed(surface);
    // Clear just a search-field-sized area of the larger compositor surface.
    // The old frame must survive outside the damaged region, including padding.
    enum { areaW = 640, areaH = 56 };
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetWidth = areaW;
    pass.renderTargetHeight = areaH;
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    cb = [[device newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    assert(enc);
    [enc endEncoding];
    atomic_store(&rn_test_scanout_backoff, 1);
    [cb commit];
    [cb waitUntilCompleted];
    atomic_store(&rn_test_scanout_backoff, 0);
    assert(cb.status == MTLCommandBufferStatusCompleted && writer->scanoutSkipRemaining == backoff - 1);
    assert(IOSurfaceGetSeed(surface) != oldSeed);
    [reader getBytes:&seen bytesPerRow:4 fromRegion:pixel mipmapLevel:0];
    if (seen) fprintf(stderr, "scanout backoff: seed %u -> %u, expected transparent, saw %08x\n",
                      oldSeed, IOSurfaceGetSeed(surface), seen);
    assert(seen == 0);
    assert(!IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL));
    base = IOSurfaceGetBaseAddress(surface);
    for (size_t y = 0; y < height; y++) {
        const uint32_t *pixels = (const uint32_t *)(base + y * pitch);
        for (size_t x = 0; x < width; x++)
            assert(pixels[x] == ((x < areaW && y < areaH) ? 0 : 0xffff0000u));
        for (size_t x = row; x < pitch; x++) assert(base[y * pitch + x] == 0xa5);
    }
    assert(!IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL));
    puts("IOSurface former scanout source: partial clear, second wrapper and padding during DCN backoff: PASS");
    test_surface_seed_validation((RedNaviMTLTexture *)texture);
    test_surface_patch_reader((RedNaviMTLTexture *)texture);
    test_surface_retry((RedNaviMTLTexture *)texture);
    test_surface_full_replacement((RedNaviMTLTexture *)texture);
    CFRelease(surface);
    puts("IOSurface cold writeback: one submission, published seed, pixels and row padding: PASS");
}

static BOOL upload_gpu_only(RedNaviMTLTexture *texture, const void *pixels) {
    const size_t row = texture->w * texture->texel, length = texture->h * row;
    __attribute__((objc_precise_lifetime)) RedNaviMTLBuffer *upload = [[RedNaviMTLBuffer alloc]
        initWithDevice:nil length:length options:MTLResourceStorageModeShared];
    if (!upload.contents) return NO;
    memcpy(upload.contents, pixels, length);
    rn_vk_render_batch *batch = rn_vk_render_batch_begin(rn_vk_shared());
    if (!batch) return NO;
    if (rn_vk_render_batch_copy_buffer_to_image(batch, upload->b, 0, row, length,
            texture->img, 0, 0, 0, 0, 0, (uint32_t)texture->w, (uint32_t)texture->h, 1) != 1 ||
        !rn_vk_render_batch_writes_image(batch, texture->img)) {
        rn_vk_render_batch_abort(batch);
        return NO;
    }
    rn_vk_render_batch_skip_readback(batch, texture->img);
    return rn_vk_render_batch_finish(batch) == 0;
}

static void test_surface_patch_rewrap(void) {
    enum { width = 512, height = 129, row = width * 4, pitch = row + 64 };
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch)});
    assert(s && !IOSurfaceLock(s, 0, NULL));
    memset(IOSurfaceGetBaseAddress(s), 0xa5, pitch * height);
    assert(!IOSurfaceUnlock(s, 0, NULL));
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:width height:height mipmapped:NO];
    rn_vk_image *cached;
    const uint32_t marker = 0x12345678;
    @autoreleasepool {
        RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:s plane:0];
        assert(t && upload_gpu_only(t, [NSMutableData dataWithLength:row * height].bytes) && [t syncToSurface]);
        for (unsigned i = 0; i < RN_SEED_WARMUP; i++) assert([t syncFromSurface]);
        assert(!IOSurfaceLock(s, 0, NULL));
        *(uint32_t *)IOSurfaceGetBaseAddress(s) = 42;
        assert(!IOSurfaceUnlock(s, 0, NULL));
        [t replaceRegion:MTLRegionMake2D(1, 0, 1, 1) mipmapLevel:0 withBytes:&marker bytesPerRow:4];
        assert(!t->surfSeedValid);
        failSurfaceLock = s;
        [t replaceRegion:MTLRegionMake2D(2, 0, 1, 1) mipmapLevel:0 withBytes:&marker bytesPerRow:4];
        failSurfaceLock = NULL;
        assert(!rn_vk_image_mirror_valid(t->img));
        cached = t->img;
    }
    RedNaviMTLTexture *next = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:s plane:0];
    assert(next && next->img == cached && [next syncToSurface]);
    assert(!IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL));
    uint32_t *base = IOSurfaceGetBaseAddress(s);
    assert(base[0] == 42 && base[1] == marker && !base[2] && base[width] == 0xa5a5a5a5);
    assert(!IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL));

    // Deliberately emulate a producer modifying pixels without a seed bump.
    for (unsigned i = 0; i < RN_SEED_WARMUP; i++) assert([next syncFromSurface]);
    const uint32_t seed = IOSurfaceGetSeed(s);
    atomic_store(&next->seedSample, 0);
    for (unsigned i = 0; i < 3; i++) {
        base[0] = 43 + i;
        assert(IOSurfaceGetSeed(s) == seed && [next syncFromSurface]);
        assert(next->seedUntrusted && *(uint32_t *)rn_vk_image_staging(next->img) == base[0]);
    }
    CFRelease(s);
    puts("surface-cache-owner: pending edits survived failed patch and rewrap; untrusted seed rechecked every read");
}

static int surface_cache_owner_main(const char *dir, BOOL hardware) {
    @autoreleasepool {
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        enum { width = 8, height = 4 };
        NSDictionary *properties = @{
            (__bridge NSString *)kIOSurfaceWidth: @(width),
            (__bridge NSString *)kIOSurfaceHeight: @(height),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        };
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:width height:height mipmapped:NO];
        uint32_t want[width * height];
        for (unsigned i = 0; i < width * height; i++) want[i] = 0xff203000u | i;
        IOSurfaceID surfaceID = 0;
        uint32_t seed = 0;
        @autoreleasepool {
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
            if (!surface) return 1;
            surfaceID = IOSurfaceGetID(surface);
            RedNaviMTLTexture *texture = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:surface plane:0];
            CFRelease(surface);
            if (!texture || !upload_gpu_only(texture, want) || ![texture advanceSurfaceSeedOnly]) return 1;
            seed = texture->surfSeed;
            if (!rn_vk_image_gpu_seed_matches(texture->img, seed)) return 1;
        }

        IOSurfaceRef retained = IOSurfaceLookup(surfaceID);
        if (!retained) {
            fprintf(stderr, "surface-cache-owner: backing disappeared while the GPU seed was cached\n");
            return 1;
        }
        RedNaviMTLTexture *next = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:retained plane:0];
        CFRelease(retained);
        if (!next || !rn_vk_image_gpu_seed_matches(next->img, seed)) return 1;

        uint32_t seen[width * height] = {0};
        [next getBytes:seen bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
        if (memcmp(seen, want, sizeof(want))) {
            fprintf(stderr, "surface-cache-owner: rewrapped texture returned different pixels\n");
            return 1;
        }
        // The seed-only publication never wrote the CPU plane. A partial CPU
        // update must publish the GPU pixels outside its rectangle as well.
        want[width + 3] = 0x73489201;
        [next replaceRegion:MTLRegionMake2D(3, 1, 1, 1) mipmapLevel:0 withBytes:&want[width + 3] bytesPerRow:4];
        if (IOSurfaceLock(next->surf, kIOSurfaceLockReadOnly, NULL)) return 1;
        const uint8_t *plane = IOSurfaceGetBaseAddress(next->surf);
        BOOL matches = plane != NULL;
        for (unsigned y = 0; matches && y < height; y++)
            matches = !memcmp(plane + next->surfPitch * y, want + width * y, width * 4);
        if (IOSurfaceUnlock(next->surf, kIOSurfaceLockReadOnly, NULL) || !matches) {
            fprintf(stderr, "surface-cache-owner: region write lost GPU-authoritative surrounding pixels\n");
            return 1;
        }
        if (!hardware) {
            // A rejected full overwrite must leave GPU-only pixels authoritative.
            // A successful retry must not download the image it is replacing.
            assert(upload_gpu_only(next, want) && [next advanceSurfaceSeedOnly]);
            const uint32_t gpuSeed = next->surfSeed;
            const uint64_t before = rn_vk_submitted_serial(rn_vk_shared());
            const MTLRegion full = MTLRegionMake2D(0, 0, width, height);
            for (unsigned i = 0; i < width * height; i++) want[i] ^= 0x00ffff00;
            failSurfaceLock = next->surf;
            [next replaceRegion:full mipmapLevel:0 withBytes:want bytesPerRow:0];
            failSurfaceLock = NULL;
            assert(rn_vk_image_gpu_seed_matches(next->img, gpuSeed) && !rn_vk_image_host_copy_current(next->img));
            [next replaceRegion:full mipmapLevel:0 withBytes:want bytesPerRow:0];
            assert(!rn_vk_image_gpu_seed_matches(next->img, gpuSeed) && rn_vk_image_has_host_upload(next->img));
            assert(rn_vk_image_mirror_valid(next->img) && next->surfSeedValid && next->surfSeed == IOSurfaceGetSeed(next->surf));
            [next getBytes:seen bytesPerRow:width * 4 fromRegion:full mipmapLevel:0];
            assert(!memcmp(seen, want, sizeof(want)) && rn_vk_submitted_serial(rn_vk_shared()) == before);
            puts("surface-cache-owner: full replacement after a failed lock needed no readback");
            test_surface_patch_rewrap();
        }
        puts("surface-cache-owner: cached GPU authority retained the IOSurface and preserved the rewrapped pixels");
        return 0;
    }
}

static int video_plane_import_main(const char *dir, BOOL hardware) {
    if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
    const unsigned widths[] = {480, 1280, 1920}, heights[] = {270, 720, 1080};
    for (unsigned i = 0; i < 3; i++) @autoreleasepool {
        CVPixelBufferRef pb = NULL;
        NSDictionary *props = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
        assert(CVPixelBufferCreate(NULL, widths[i], heights[i], kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                                   (__bridge CFDictionaryRef)props, &pb) == kCVReturnSuccess);
        IOSurfaceRef io = CVPixelBufferGetIOSurface(pb);
        assert(io && IOSurfaceGetPlaneCount(io) == 2);
        RNDispatch *op = [RNDispatch new];
        op->pso = [RedNaviMTLComputePipelineState new];
        op->pso->nbind = 2;
        for (unsigned p = 0; p < 2; p++) {
            MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
                p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm width:IOSurfaceGetWidthOfPlane(io,p)
                height:IOSurfaceGetHeightOfPlane(io,p) mipmapped:NO];
            op->texs[p] = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:io plane:p];
            assert(op->texs[p]);
            op->pso->metalIndex[p] = p;
            op->pso->kind[p] = RN_VK_SAMPLED_IMAGE;
        }
        for (unsigned frame = 0; frame < 3; frame++) {
            if (frame < 2) {
                assert(IOSurfaceLock(io, 0, NULL) == kIOReturnSuccess);
                for (unsigned p = 0; p < 2; p++)
                    memset(IOSurfaceGetBaseAddressOfPlane(io,p), 17 + p * 100 + frame,
                           IOSurfaceGetBytesPerRowOfPlane(io,p) * IOSurfaceGetHeightOfPlane(io,p));
                assert(IOSurfaceUnlock(io, 0, NULL) == kIOReturnSuccess);
            }
            assert(rn_import_segment(@[op], 0, nil));
            for (unsigned p = 0; p < 2; p++) {
                RedNaviMTLTexture *t = op->texs[p];
                rn_vk *vk = rn_vk_shared();
                const size_t row = t->w * t->texel, n = row * t->h;
                // Inject a denied read on the second frame, then re-import
                // without a seed change. Never substitute for an unsafe write or OOM.
                assert(!rn_blank_unreadable_video(t, vk, NO, kIOReturnNotReadable));
                assert(!rn_blank_unreadable_video(t, vk, YES, kIOReturnNoMemory));
                if (frame == 1) assert(rn_blank_unreadable_video(t, vk, YES, kIOReturnNotReadable));
                rn_vk_buffer *out = rn_vk_buffer_create(vk, n);
                rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
                assert(out && batch && rn_vk_render_batch_copy_image_to_buffer(batch, t->img, 0, 0, 0, 0, 0,
                       (uint32_t)t->w, (uint32_t)t->h, 1, out, 0, row, n) == 1);
                assert(!rn_vk_render_batch_finish(batch));
                const uint8_t *bytes = rn_vk_buffer_contents(out);
                assert(bytes);
                const unsigned expected = frame == 1 ? (p ? 128 : 16) : 17 + p * 100 + (frame != 0);
                for (size_t j = 0; j < n; j++) assert(bytes[j] == expected);
                rn_vk_buffer_destroy(vk, out);
            }
        }
        CFRelease(pb);
    }
    puts("420v: Y and UV imports matched at all three video sizes");
    return 0;
}

// Real GPU image, offscreen slot and host export. Only the caller identity and
// DCN lease transport are simulated; no IOConnect call is made on a live slot.
enum { pipeWidth = 1920, pipeHeight = 1080, pipeRow = pipeWidth * 4, pipePitch = pipeRow + 64 };
static rn_vk_buffer *pipeSlot;
static uint32_t pipeID, pipeSeed;
static unsigned pipeAcquires, pipeFinishes, pipeRecycles;
static BOOL pipeReject, pipeAbort;
static dispatch_semaphore_t atFinish, allowFinish, atRecycle, allowRecycle;
static void pipe_wait(dispatch_semaphore_t sem) {
    assert(!dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
}
static kern_return_t pipe_test_io(io_connect_t port, uint32_t selector, const void *in, size_t size,
                                  void *out, size_t *outSize) {
    if (!pipeSlot && !(pipeID && port == MACH_PORT_DEAD))
        return IOConnectCallStructMethod(port, selector, in, size, out, outSize);
    assert(port == MACH_PORT_DEAD);
    if (selector == RN_UC_DCN_ACQUIRE) {
        const struct rn_uc_dcn_acquire *req = in;
        assert(size == sizeof(*req) && req->iosurface_id == pipeID && *outSize == sizeof(struct rn_uc_dcn_lease));
        assert(req->width == pipeWidth && req->height == pipeHeight);
        *(struct rn_uc_dcn_lease *)out = (struct rn_uc_dcn_lease){.token = ++pipeAcquires, .surface = 1};
        return KERN_SUCCESS;
    }
    const struct rn_uc_dcn_finish *f = in;
    assert(selector == RN_UC_DCN_FINISH && size == sizeof(*f) && f->surface == 1);
    assert(f->token == pipeAcquires && ++pipeFinishes == pipeAcquires);
    assert(f->ready == (pipeAbort ? RN_DCN_FINISH_ABORT : RN_DCN_FINISH_READY));
    pipeSeed = f->seed;
    if (atFinish) {
        dispatch_semaphore_signal(atFinish);
        pipe_wait(allowFinish);
    }
    return pipeReject ? kIOReturnNotReady : KERN_SUCCESS;
}

// A different display size was accepted earlier. Two misses delay a probe,
// but the first retry after backoff must reach the simulated DCN connection.
static void test_scanout_mode_change(void) {
    RNMockSurfaceTexture *t = [RNMockSurfaceTexture new];
    t->surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth: @(pipeWidth), (id)kIOSurfaceHeight: @(pipeHeight),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    assert(t->surf && !pipeSlot && !pipeID);
    t->w = pipeWidth;
    t->h = pipeHeight;
    t->d = 1;
    pipeID = t->surfId = IOSurfaceGetID(t->surf);
    assert(pipeID);
    const uint64_t prior = atomic_exchange(&g_scanoutDims, ((uint64_t)1280 << 32) | 720u);
    rn_note_scanout_probe_result(t, kIOReturnNotFound);
    rn_note_scanout_probe_result(t, kIOReturnNotFound);
    const unsigned delay = t->scanoutSkipRemaining;
    assert(delay && delay <= 1024);
    for (unsigned i = 0; i < delay; i++) assert(rn_stage_scanout(NULL, MACH_PORT_DEAD, t, NO));
    assert(!pipeAcquires && !t->scanoutSkipRemaining && t->scanoutMissStreak == 2);
    struct rn_uc_dcn_lease lease = {0};
    const kern_return_t rc = rn_scanout_acquire(MACH_PORT_DEAD, t, &lease);
    assert(rc == kIOReturnSuccess && pipeAcquires == 1);
    rn_note_scanout_probe_result(t, rc);
    assert(!t->scanoutMissStreak && !t->scanoutSkipRemaining);
    assert(atomic_load(&g_scanoutDims) == (((uint64_t)pipeWidth << 32) | pipeHeight));
    pipeAbort = YES;
    assert(rn_scanout_finish(MACH_PORT_DEAD, lease, 0, NO) == kIOReturnSuccess && pipeFinishes == 1);
    pipeAbort = NO;
    pipeID = pipeAcquires = pipeFinishes = 0;
    atomic_store(&g_scanoutDims, prior);
}

static void pipe_restore(void *ctx) { (void)ctx; assert(0 && "unexpected abort"); }
static void pipe_recycle(void *ctx) {
    assert(ctx == pipeSlot);
    pipeRecycles++;
    dispatch_semaphore_signal(atRecycle);
    pipe_wait(allowRecycle);
}
static int pipe_test_copy(rn_vk_render_batch *batch, rn_vk_image *image, uint32_t slot, int tenBit) {
    if (!pipeSlot) return rn_vk_render_batch_scanout_ex(batch, image, slot, tenBit);
    assert(slot == 1);
    if (atRecycle) assert(rn_vk_render_batch_track_managed(batch, pipeSlot, pipe_restore, pipe_recycle));
    return rn_vk_render_batch_copy_image_to_buffer(batch, image, 0, 0, 0, 0, 0, pipeWidth, pipeHeight, 1,
                                                  pipeSlot, 0, pipeRow, pipeRow * pipeHeight) == 1;
}

static void pipe_pixels(IOSurfaceRef io, uint32_t pixel, uint32_t prior) {
    assert(pipeSeed != prior && IOSurfaceGetSeed(io) == pipeSeed);
    assert(!IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL));
    const uint8_t *host = IOSurfaceGetBaseAddress(io);
    const uint32_t *slot = rn_vk_buffer_contents(pipeSlot);
    assert(host && slot);
    for (unsigned y = 0; y < pipeHeight; y++) {
        const uint32_t *line = (const uint32_t *)(host + y * pipePitch);
        for (unsigned x = 0; x < pipeWidth; x++) {
            assert(line[x] == pixel && slot[y * pipeWidth + x] == pixel);
        }
        for (unsigned x = pipeRow; x < pipePitch; x++) assert(host[y * pipePitch + x] == 0xa5);
    }
    assert(!IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL));
}

static id<MTLDevice> rn_test_metal3_device(void);
static int pipe_handoff_main(const char *dir, BOOL hardware, BOOL timing) {
    @autoreleasepool {
        alarm(60);
        setenv("RN_METAL_COMPUTE", "1", 1);
        setenv("RN_MTL_DCN_DIRECT", "0", 1);
        setenv("RN_MTL_GPU_SURFACE_SHARE", "0", 1);
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        id<MTLDevice> device = rn_test_metal3_device();
        rn_vk *vk = rn_vk_shared();
        assert(device && vk && rn_async_frames_enabled() && !rn_scanout_handoff_enabled());
        const BOOL enabled = rn_pipe_handoff_enabled();
        assert(hardware || enabled);
        const BOOL gpuExport = hardware && rn_env_flags()->gpuWriteback;
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth: @(pipeWidth), (id)kIOSurfaceHeight: @(pipeHeight),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(pipePitch),
            (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
        assert(io && IOSurfaceGetBytesPerRow(io) == pipePitch && !IOSurfaceLock(io, 0, NULL));
        memset(IOSurfaceGetBaseAddress(io), 0xa5, pipePitch * pipeHeight);
        assert(!IOSurfaceUnlock(io, 0, NULL));
        pipeID = IOSurfaceGetID(io);
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:pipeWidth height:pipeHeight mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> writer = [device newTextureWithDescriptor:desc iosurface:io plane:0];
        id<MTLTexture> reader = [device newTextureWithDescriptor:desc iosurface:io plane:0];
        assert(writer && reader && writer != reader);
        RedNaviMTLTexture *t = (RedNaviMTLTexture *)writer;
        const uint32_t caps = RN_CAP_DISPLAY_ROLE_ENFORCED | RN_CAP_DISPLAY_ROLE | RN_CAP_DCN_ASYNC_FENCE;
        RNScanoutCopy lease = {t, {.token = 1, .surface = 1}, NO};
        NSOrderedSet *writes = [NSOrderedSet orderedSetWithObject:t];
        assert(rn_pipe_lease_covered(caps, &lease, 1, writes, @[writer], NULL));
        assert(!rn_pipe_lease_covered(caps, &lease, 2, writes, @[writer], NULL));
        assert(!rn_pipe_lease_covered(caps, &lease, 1, writes, @[reader], NULL));
        assert(!rn_pipe_lease_covered(caps, &lease, 1, writes, @[], NULL));
        assert(!rn_pipe_lease_covered(caps, &lease, 1, [NSOrderedSet orderedSetWithArray:@[writer, reader]], @[writer], NULL));
        RNDmaEntry alias = {.texture = (RedNaviMTLTexture *)reader};
        RNDmaImport imports = {.entries = &alias, .count = 1};
        assert(!rn_pipe_lease_covered(caps, &lease, 1, writes, @[writer], &imports));
        pipeSlot = rn_vk_buffer_create(vk, pipeRow * pipeHeight);
        assert(pipeSlot);
        atomic_store(&rn_test_scanout_backoff, 1);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        // No forced stalls, handlers or managed-upload hook in timing mode.
        // Report SPI and completion separately; this is not a desktop FPS test.
        if (timing) {
            assert(gpuExport);
            atomic_store(&g_direct_scanout_caps, caps);
            pipeTestSite = "RunFullDisplayPipe";
            const uint64_t serial = rn_vk_submitted_serial(vk);
            for (unsigned i = 0; i < 220; i++) @autoreleasepool {
                RedNaviMTLCommandBuffer *cb = (id)clearFrame(queue, writer, MTLClearColorMake(!(i % 2), i % 2, 0, 1));
                const uint32_t prior = IOSurfaceGetSeed(io);
                const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                [cb commitAndWaitUntilSubmitted];
                const uint64_t visible = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                [cb waitUntilCompleted];
                const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                assert(atomic_load(&cb->pipeVisible) == enabled && cb.status == MTLCommandBufferStatusCompleted);
                assert(pipeFinishes == i + 1 && pipeSeed != prior && IOSurfaceGetSeed(io) == pipeSeed);
                if (i == 0 || i == 219) pipe_pixels(io, i % 2 ? 0xff00ff00u : 0xffff0000u, prior);
                if (i >= 20) printf("pipe_ns %llu %llu\n", (unsigned long long)(visible - start), (unsigned long long)(end - start));
            }
            assert(rn_vk_submitted_serial(vk) == serial + 220);
            pipeTestSite = NULL;
        }
        const unsigned rounds = timing ? 0 : enabled && gpuExport ? 8 : 2;
        for (unsigned i = 0; i < rounds; i++) @autoreleasepool {
            const BOOL early = enabled && gpuExport && (i < 2 || i == 7);
            pipeReject = i == 5;
            pipeAbort = i == 6;
            pipeFailWriteUnlock = pipeAbort ? io : NULL;
            atomic_store(&g_direct_scanout_caps, i == 4 ? caps & ~RN_CAP_DISPLAY_ROLE : caps);
            atFinish = dispatch_semaphore_create(0); allowFinish = dispatch_semaphore_create(0);
            atRecycle = dispatch_semaphore_create(0); allowRecycle = dispatch_semaphore_create(0);
            dispatch_semaphore_t returned = dispatch_semaphore_create(0), callback = dispatch_semaphore_create(0);
            dispatch_semaphore_t releaseHandler = dispatch_semaphore_create(0);
            const uint32_t prior = IOSurfaceGetSeed(io);
            const uint32_t pixel = i % 2 ? 0xff00ff00u : 0xffff0000u;
            RedNaviMTLCommandBuffer *cb = (id)clearFrame(queue, writer, MTLClearColorMake(!(i % 2), i % 2, 0, 1));
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                assert(done == (id)cb);
                dispatch_semaphore_signal(callback);
                pipe_wait(releaseHandler);
            }];
            const uint64_t before = rn_vk_submitted_serial(vk);
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                pipeTestSite = i == 2 ? "AccessComplete" : i == 3 ? "unrecognized" : "RunFullDisplayPipe";
                [cb commitAndWaitUntilSubmitted];
                pipeTestSite = NULL;
                dispatch_semaphore_signal(returned);
            });
            if (early || pipeReject || pipeAbort) {
                pipe_wait(atFinish);
                assert(dispatch_semaphore_wait(returned, DISPATCH_TIME_NOW) != 0);
                dispatch_semaphore_signal(allowFinish);
                pipe_wait(atRecycle);
                if (early) {
                    pipe_wait(returned);
                    assert(atomic_load(&cb->pipeVisible) && cb.status == MTLCommandBufferStatusScheduled);
                    pipe_pixels(io, pixel, prior);
                }
                dispatch_semaphore_signal(allowRecycle);
            } else {
                pipe_wait(atRecycle);
                assert(!cb->pipeVisibility);
                dispatch_semaphore_signal(allowRecycle);
                pipe_wait(atFinish);
                dispatch_semaphore_signal(allowFinish);
            }
            pipe_wait(callback);
            if (!early) assert(dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_MSEC)) != 0);
            dispatch_semaphore_signal(releaseHandler);
            if (!early) pipe_wait(returned);
            [cb waitUntilCompleted];
            assert(atomic_load(&cb->pipeVisible) == early && !atomic_load(&cb->asyncScanoutHandedOff));
            assert(cb.status == (pipeReject || pipeAbort ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted));
            assert(pipeFinishes == i + 1 && pipeAcquires == i + 1 && pipeRecycles == i + 1);
            assert(rn_vk_submitted_serial(vk) == before + 1);
            if (!pipeReject && !pipeAbort) {
                pipe_pixels(io, pixel, prior);
                uint32_t seen = 0;
                [reader getBytes:&seen bytesPerRow:4 fromRegion:MTLRegionMake2D(11, 13, 1, 1) mipmapLevel:0];
                assert(seen == pixel);
            }
        }
        dispatch_sync(frameRetirement, ^{});
        if (!timing) {
            // The final successful frame is green. Clear exactly 10% to red,
            // with the same real full export and simulated display as above.
            atFinish = atRecycle = nil;
            atomic_store(&g_direct_scanout_caps, caps);
            BOOL explicitReport = NO;
            const BOOL reporting = rn_diag_report_interval(&explicitReport) != 0;
            const RNCovTotals initial = rn_cov_snapshot();
            // Explicit logging includes the role-less frame. Automatic role
            // logging excludes it. Rejected finish and failed unlock never count.
            const unsigned full = !reporting ? 0 : rounds == 2 ? 2 : (explicitReport ? 4 : 3);
            assert(initial.total == full && initial.buckets[RN_COV_FULL] == full && initial.flags[RN_COV_CLEAR] == full);
            const uint32_t prior = IOSurfaceGetSeed(io);
            const uint64_t serial = rn_vk_submitted_serial(vk);
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.renderTargetWidth = 576; pass.renderTargetHeight = 360;
            pass.colorAttachments[0].texture = writer;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(1,0,0,1);
            RedNaviMTLCommandBuffer *cb = (id)[queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            assert(enc); [enc endEncoding];
            pipeTestSite = "RunFullDisplayPipe";
            [cb commitAndWaitUntilSubmitted];
            pipeTestSite = NULL;
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && pipeFinishes == rounds+1);
            assert(pipeSeed != prior && pipeSeed == IOSurfaceGetSeed(io));
            // A partial clear loads old pixels. With GPU export disabled, RADV
            // can import them by DMA and submit a separate host_sync readback.
            const uint64_t submits = rn_vk_submitted_serial(vk) - serial;
            assert(submits == 1 || (hardware && !gpuExport && submits == 2));
            const RNCovTotals done = rn_cov_snapshot();
            assert(done.total == full+reporting && done.buckets[RN_COV_10] == reporting && done.flags[RN_COV_PART_CLEAR] == reporting);
            assert(done.host == (gpuExport ? done.total : 0) && done.hostPartial == (gpuExport && reporting));
            assert(done.hostPixels == done.host*pipeWidth*pipeHeight && done.hostBound == done.hostPixels - done.hostPartial*1866240);
            assert(!IOSurfaceLock(io, kIOSurfaceLockReadOnly, NULL));
            const uint8_t *base = IOSurfaceGetBaseAddress(io);
            const uint32_t *slot = rn_vk_buffer_contents(pipeSlot);
            for (unsigned y = 0; y < pipeHeight; y++) {
                const uint32_t *line = (const uint32_t *)(base + y*pipePitch);
                for (unsigned x = 0; x < pipeWidth; x++) {
                    uint32_t expected = x < 576 && y < 360 ? 0xffff0000u : 0xff00ff00u;
                    assert(line[x] == expected && slot[y*pipeWidth+x] == expected);
                }
                for (unsigned x = pipeRow; x < pipePitch; x++) assert(base[y*pipePitch+x] == 0xa5);
            }
            assert(!IOSurfaceUnlock(io, kIOSurfaceLockReadOnly, NULL));
            rn_diag_report(YES);
        }
        atomic_store(&rn_test_scanout_backoff, 0);
        rn_vk_buffer_destroy(vk, pipeSlot);
        pipeSlot = NULL;
        CFRelease(io);
        if (timing) { puts("display-pipe timing: PASS (220 frames, simulated DCN)"); return 0; }
        printf("display-pipe: PASS (%s, enabled=%d GPU export=%d, %u frames, simulated DCN, host+slot pixels, seed, padding, reader, completion order)\n",
               rn_vk_device_name(vk), enabled, gpuExport, rounds + 1);
        return 0;
    }
}

// Inject only the diagnostic writer record. The two wrappers, import, transfer and pixel check are real.
// This test never acquires a display lease or changes scanout configuration.
static int lease_import_main(const char *dir, BOOL hardware) {
    @autoreleasepool {
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        const BOOL dma = getenv("RN_MTL_IOSURFACE_HOST_IMPORT") && !strcmp(getenv("RN_MTL_IOSURFACE_HOST_IMPORT"), "1");
        enum { width = 160, height = 64, row = width * 4, pitch = 704, bytes = row * height };
        NSDictionary *props = @{
            (__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch)
        };
        IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        assert(io && IOSurfaceGetBytesPerRow(io) == pitch);
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:width height:height mipmapped:NO];
        RedNaviMTLTexture *writer = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:io plane:0];
        RedNaviMTLTexture *reader = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:io plane:0];
        CFRelease(io);
        assert(writer && reader && writer->surfId == reader->surfId);
        const uint64_t w = rn_vk_surface_image_id(writer->img), r = rn_vk_surface_image_id(reader->img);
        assert(w && r && w != r);
        RNRenderPass *pass = [RNRenderPass new];
        pass->nt = 1;
        pass->tex[0] = reader;
        rn_vk *vk = rn_vk_shared();
        for (unsigned round = 0; round < 3; round++) {
            assert(!IOSurfaceLock(writer->surf, 0, NULL));
            uint8_t *src = IOSurfaceGetBaseAddress(writer->surf);
            assert(src);
            for (unsigned y = 0; y < height; y++)
                for (unsigned x = 0; x < pitch; x++) src[y * pitch + x] = (uint8_t)(x + 7 * y + 31 * round);
            assert(!IOSurfaceUnlock(writer->surf, 0, NULL));
            const uint32_t seed = IOSurfaceGetSeed(writer->surf);
            rn_diag_leased_write(writer->surfId, 0, seed, RN_DIAG_CALLER_DISPLAY_PIPE, w);
            RNDmaImport pending = {0};
            RNCompositeFlow flow = {0};
            assert(rn_import_segment_dma_frame(@[pass], 0, nil, round ? &pending : NULL, nil, nil, nil, nil,
                                               RN_DIAG_CALLER_COMPOSITE, &flow));
            // With no pending list the import cannot defer, even without a write target.
            const unsigned immediate = dma && !round;
            assert(flow.immediate == immediate && flow.noDefer == immediate && !flow.blockedRW && !flow.vram);
            assert(flow.immediateCopies == immediate && flow.immediateBytes == immediate * bytes);
            assert(flow.dma.waits == immediate && !flow.immediateFallback && !flow.deferred);
            assert(flow.scan && flow.lock && (dma ? !flow.lockedCopy : flow.lockedCopy > 0));
            if (dma && round) {
                assert(pending.count == 1 && rn_diag_event_count == round);
                RNDmaImport *moved = rn_move_dma_import(&pending);
                assert(moved && !pending.count && moved->entries[0].diagRead.serial);
                if (round == 1) {
                    rn_vk_render_batch *upload = rn_vk_render_batch_begin_async(vk);
                    assert(upload && rn_vk_render_batch_import_host(upload, moved->copies, moved->count) == 1);
                    assert(!rn_vk_render_batch_submit(upload));
                    assert(rn_diag_event_count == round);
                    assert(!rn_vk_render_batch_retire(upload));
                    assert(rn_finish_dma_import(moved, YES));
                } else assert(rn_fallback_dma_import(moved));
                free(moved);
            } else assert(!pending.count);
            assert(rn_diag_event_count == round + 1);
            RNDiagImportEvent event = rn_diag_events[round];
            assert(event.read.writer == RN_DIAG_CALLER_DISPLAY_PIPE && event.read.reader == RN_DIAG_CALLER_COMPOSITE);
            assert(event.read.image == RN_IMAGE_DIFFERENT && event.read.fallback == (dma && round == 2));
            assert(event.result == (dma && round != 2 ? RN_IMPORT_DMA : RN_IMPORT_STAGING));
            rn_vk_buffer *out = rn_vk_buffer_create(vk, bytes);
            rn_vk_render_batch *batch = rn_vk_render_batch_begin(vk);
            assert(out && batch && rn_vk_render_batch_copy_image_to_buffer(batch, reader->img, 0, 0, 0, 0, 0,
                width, height, 1, out, 0, row, bytes) == 1);
            assert(!rn_vk_render_batch_finish(batch));
            const uint8_t *seen = rn_vk_buffer_contents(out);
            assert(seen);
            for (unsigned y = 0; y < height; y++)
                for (unsigned x = 0; x < row; x++) assert(seen[y * row + x] == (uint8_t)(x + 7 * y + 31 * round));
            rn_vk_buffer_destroy(vk, out);
            assert(rn_import_segment(@[pass], 0, nil));
            assert(atomic_load(&rn_diag_leased_host_reads) == round + 1 && rn_diag_event_count == round + 1);
        }
        rn_diag_report(YES);
        printf("lease-import: PASS (%s, 3 generations, distinct images, unchanged-seed rereads, pixel comparison)\n",
               dma ? "immediate DMA, moved DMA, forced fallback" : "staging");
        return 0;
    }
}

static int surface_dma_seed_main(const char *dir) {
    @autoreleasepool {
        if (!offscreen_test_radv_dir(dir)) return 2;
        enum { width = 160, height = 64, pitch = 704 };
        NSDictionary *properties = @{
            (__bridge NSString *)kIOSurfaceWidth: @(width),
            (__bridge NSString *)kIOSurfaceHeight: @(height),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
        };
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        if (!surface) return 1;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:width height:height mipmapped:NO];
        RedNaviMTLTexture *texture = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:surface plane:0];
        CFRelease(surface);
        if (!texture || texture->surfPitch != pitch || IOSurfaceLock(texture->surf, 0, NULL)) return 1;
        uint8_t *bytes = IOSurfaceGetBaseAddress(texture->surf);
        if (bytes) memset(bytes, 0x42, height * pitch);
        if (IOSurfaceUnlock(texture->surf, 0, NULL) || !bytes) return 1;
        const uint32_t seed = IOSurfaceGetSeed(texture->surf);
        RNDispatch *dispatch = [RNDispatch new];
        dispatch->pso = [RedNaviMTLComputePipelineState new];
        dispatch->pso->nbind = 1;
        dispatch->pso->kind[0] = RN_VK_SAMPLED_IMAGE;
        dispatch->texs[0] = texture;
        NSArray *records = @[dispatch];
        atomic_store(&texture->seedSample, 1);
        for (unsigned i = 0; i <= RN_SEED_WARMUP; i++) {
            if (!rn_import_segment(records, 0, nil) || !rn_vk_image_host_imported(texture->img)) {
                fprintf(stderr, "surface-dma-seed: host DMA was not used; enable RN_MTL_IOSURFACE_HOST_IMPORT=1\n");
                return 1;
            }
        }

        // A producer can update the pixels while leaving the IOSurface seed unchanged.
        bytes[(height - 1) * pitch + (width - 1) * 4] = 0x73;
        if (IOSurfaceGetSeed(texture->surf) != seed || !rn_import_segment(records, 0, nil) ||
            !rn_vk_image_host_imported(texture->img) || !rn_vk_image_sync_to_host(rn_vk_shared(), texture->img)) return 1;
        const uint8_t *seen = rn_vk_image_staging(texture->img);
        if (!seen) return 1;
        for (unsigned y = 0; y < height; y++) {
            for (unsigned x = 0; x < width * 4; x++) {
                if (seen[y * width * 4 + x] != bytes[y * pitch + x]) {
                    fprintf(stderr, "surface-dma-seed: GPU readback differed at row %u byte %u\n", y, x);
                    return 1;
                }
            }
            for (unsigned x = width * 4; x < pitch; x++)
                if (bytes[y * pitch + x] != 0x42) return 1;
        }
        puts("surface-dma-seed: host DMA copied changed pixels at the same seed and preserved source padding");
        return 0;
    }
}

static int shared_publish_failure_main(const char *dir, BOOL hardware) {
    @autoreleasepool {
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        enum { width = 8, height = 4, row = width * 4, pitch = 64 };
        NSDictionary *properties = @{
            (__bridge NSString *)kIOSurfaceWidth: @(width),
            (__bridge NSString *)kIOSurfaceHeight: @(height),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
            (__bridge NSString *)kIOSurfacePixelFormat: @0x42475241u,
        };
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        if (!surface) return 1;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:width height:height mipmapped:NO];
        RedNaviMTLTexture *texture = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:desc iosurface:surface plane:0];
        CFRelease(surface);
        if (!texture || IOSurfaceGetBytesPerRow(texture->surf) != pitch || IOSurfaceLock(texture->surf, 0, NULL)) return 1;
        memset(IOSurfaceGetBaseAddress(texture->surf), 0xa5, height * pitch);
        if (IOSurfaceUnlock(texture->surf, 0, NULL)) return 1;

        uint8_t want[height * row];
        for (unsigned i = 0; i < sizeof(want); i++) want[i] = i ^ 0x3c;
        if (!upload_gpu_only(texture, want)) return 1;

        // Simulate a completed shared export whose connection disappears
        // before publication. The previous generation must lose authority.
        rn_vk_image_set_shared_vram_gen(texture->img, 41);
        RNCompositeSample sample = {0};
        if (!rn_writeback_surfaces([NSOrderedSet orderedSetWithObject:texture], [NSSet setWithObject:texture], 0, &sample)) {
            fprintf(stderr, "shared-publish-failure: no CPU fallback\n");
            return 1;
        }
        if (IOSurfaceLock(texture->surf, kIOSurfaceLockReadOnly, NULL)) return 1;
        const uint8_t *pixels = IOSurfaceGetBaseAddress(texture->surf);
        BOOL exact = YES;
        for (unsigned y = 0; y < height; y++) {
            exact &= !memcmp(pixels + y * pitch, want + y * row, row);
            for (unsigned x = row; x < pitch; x++) exact &= pixels[y * pitch + x] == 0xa5;
        }
        if (IOSurfaceUnlock(texture->surf, kIOSurfaceLockReadOnly, NULL)) return 1;
        if (!exact || rn_vk_image_shared_vram_gen(texture->img) != 0 ||
            rn_vk_image_gpu_seed_matches(texture->img, IOSurfaceGetSeed(texture->surf))) {
            fprintf(stderr, "shared-publish-failure: stale pixels, modified padding or an authoritative GPU generation\n");
            return 1;
        }
        puts("shared-publish-failure: refused publication restored exact IOSurface pixels and cleared the GPU generation");
        return 0;
    }
}

static int texture_dependency_main(const char *dir, BOOL hardware) {
    @autoreleasepool {
        if (!(hardware ? offscreen_test_radv_dir(dir) : rn_test_swiftshader_dir(dir))) return 2;
        const BOOL direct = rn_env_flags()->gpuBlits;
        RedNaviMTLTexture *texture = [[RedNaviMTLTexture alloc] initWithDevice:nil descriptor:rn_test_texture_array_descriptor()];
        RedNaviMTLCommandQueue *producer = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        RedNaviMTLCommandQueue *consumer = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
        RedNaviMTLSharedEvent *event = [[RedNaviMTLSharedEvent alloc] initLocalWithDevice:nil];
        RedNaviMTLBuffer *upload = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:RNTestTextureUploadBytes
            options:MTLResourceStorageModeShared];
        RedNaviMTLBuffer *download = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:RNTestTextureDownloadBytes
            options:MTLResourceStorageModeShared];
        // A synchronous commit waits on the calling thread, so it must commit the producer first.
        int result = rn_test_texture_dependency((id)producer, (id)consumer, (id)event, (id)texture, (id)upload, (id)download, rn_async_frames_enabled(),
            ^BOOL(id<MTLCommandBuffer> command) {
                RNFrameResources *frame = rn_prepare_frame((id)command);
                return (frame && frame->gpuDependencySafe && frame->allBlitsDeviceSafe) == direct;
            });
        if (result || !direct) return result;

        // Without an event, a later host-side buffer fill must still prevent
        // the texture upload from chaining. Only inspect these plans.
        id<MTLCommandBuffer> mixed = [producer commandBuffer];
        id<MTLBlitCommandEncoder> blit = [mixed blitCommandEncoder];
        [blit copyFromBuffer:(id)upload sourceOffset:0 sourceBytesPerRow:RNTestTexturePitch sourceBytesPerImage:RNTestTextureSlot
            sourceSize:MTLSizeMake(4, 4, 1) toTexture:(id)texture destinationSlice:1 destinationLevel:1 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit fillBuffer:(id)download range:NSMakeRange(0, 4) value:0];
        [blit endEncoding];
        RedNaviMTLCommandBuffer *cb = (id)mixed;
        RNFrameResources *aligned = rn_prepare_frame(cb);
        if (!aligned || aligned->gpuDependencySafe || !aligned->allBlitsDeviceSafe) return 1;
        RNBlit *fill = cb->records.lastObject;
        fill->size = 3;
        RNFrameResources *unaligned = rn_prepare_frame(cb);
        if (!unaligned || unaligned->allBlitsDeviceSafe) return 1;
        RNFrameResources *reader = [RNFrameResources new];
        reader->allBlitsDeviceSafe = YES;
        BOOL saw = NO;
        if (!rn_reserve_texture(reader, texture, NO) ||
            !rn_same_queue_conflict_safe(aligned, aligned->writes, reader, reader->reads, YES, NO, &saw) || !saw ||
            rn_same_queue_conflict_safe(unaligned, unaligned->writes, reader, reader->reads, YES, NO, &saw)) {
            fprintf(stderr, "texture-dependency: a buffer fallback changed texture ordering\n");
            return 1;
        }
        RNFrameResources *frame = [RNFrameResources new];
        if (!rn_reserve_texture(frame, texture, NO) || !rn_gpu_dependency_resources(frame) ||
            !rn_vk_image_ensure_staging(rn_vk_shared(), texture->img) || rn_gpu_dependency_resources(frame)) {
            fprintf(stderr, "texture-dependency: an array with a host mirror must use the host wait\n");
            return 1;
        }
        return 0;
    }
}

@interface RNMetal3TestDevice : NSObject
@property (readonly) uint64_t registryID;
@end
@implementation RNMetal3TestDevice
- (uint64_t)registryID { return 0x1234; }
// rn_compute_install overrides the queue factories found on the superclass.
- (id<MTLCommandQueue>)newCommandQueue { return nil; }
@end

static id<MTLDevice> rn_test_metal3_device(void) {
    static Class deviceClass;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class parent = [RNMetal3TestDevice class];
        deviceClass = objc_allocateClassPair(parent, "RNMetal3FixtureDevice", 0);
        assert(deviceClass);
        rn_compute_install(deviceClass, parent);
        objc_registerClassPair(deviceClass);
    });
    return [[deviceClass alloc] init];
}

#include "metal_composite.inc"

static int metal_native_dynamic_main(const char *kernelPath, const char *clientPath, const char *firstPath, const char *secondPath, const char *dir) {
    if (!rn_test_swiftshader_dir(dir)) return 2;
    setenv("RN_METAL_COMPUTE", "1", 1);
    alarm(30);
    @autoreleasepool {
        id<MTLDevice> device = rn_test_metal3_device();
        NSError *error = nil;
        id<MTLLibrary> source = [device newLibraryWithURL:[NSURL fileURLWithPath:@(firstPath)] error:&error];
        if (!source || error || source.type != MTLLibraryTypeDynamic) {
            fprintf(stderr, "native dynamic metallib: %s\n", error.localizedDescription.UTF8String ?: "wrong library type");
            return 1;
        }
        id<MTLDynamicLibrary> first = [device newDynamicLibrary:source error:&error];
        if (!first || error || ![first.installName isEqualToString:@"@loader_path/first.metallib"]) {
            fprintf(stderr, "native dynamic library: %s\n", error.localizedDescription.UTF8String ?: "wrong install name");
            return 1;
        }
        assert(![rn_test_metal3_device() newDynamicLibrary:source error:&error] && error.code == MTLDynamicLibraryErrorUnsupported);
        char temporary[] = "/tmp/rednavi-native-metallib.XXXXXX";
        assert(mkdtemp(temporary));
        NSURL *directory = [NSURL fileURLWithPath:@(temporary) isDirectory:YES];
        NSURL *serialized = [directory URLByAppendingPathComponent:@"archive.metallib"];
        assert([first serializeToURL:serialized error:&error] && !error);
        id<MTLDynamicLibrary> reloaded = [device newDynamicLibraryWithURL:serialized error:&error];
        assert(reloaded && !error && [reloaded.installName isEqualToString:first.installName]);
        id<MTLDynamicLibrary> second = [device newDynamicLibraryWithURL:[NSURL fileURLWithPath:@(secondPath)] error:&error];
        assert(second && !error);
        NSMutableData *damaged = [[NSData dataWithContentsOfFile:@(firstPath)] mutableCopy];
        damaged.length -= 4;
        assert([damaged writeToURL:serialized options:NSDataWritingAtomic error:&error]);
        assert(![device newDynamicLibraryWithURL:serialized error:&error] && error.code == MTLDynamicLibraryErrorInvalidFile);
        NSData *clientData = [NSData dataWithContentsOfFile:@(clientPath)];
        assert([clientData writeToURL:serialized options:NSDataWritingAtomic error:&error]);
        id<MTLLibrary> displacedClient = [device newLibraryWithURL:serialized error:&error];
        id<MTLFunction> displacedFunction = [displacedClient newFunctionWithName:@"dynamic_client"];
        assert(displacedFunction && ![device newComputePipelineStateWithFunction:displacedFunction error:&error] &&
            [error.localizedDescription containsString:@"Cannot load dynamic library @loader_path/first.metallib"]);
        assert([[NSFileManager defaultManager] removeItemAtURL:directory error:&error]);

        RedNaviMTLFunction *kernel = [RedNaviMTLFunction new];
        kernel->name = @"dynamic_client";
        kernel->type = MTLFunctionTypeKernel;
        kernel->dev = device;
        kernel->bitcode = [NSData dataWithContentsOfFile:@(kernelPath)];
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.libraries = @[reloaded];
        MTLCompileOptions *nativeOptions = options;
        NSArray<id<MTLDynamicLibrary>> *recorded = nil;
        assert(rn_dynamic_source_options(device, &nativeOptions, &recorded, &error));
        assert(recorded.count == 1 && !nativeOptions.libraries.count && options.libraries.count == 1);
        RedNaviMTLLibrary *compiledAIR = [RedNaviMTLLibrary new];
        compiledAIR->dev = device;
        compiledAIR->funcs = [@{kernel->name: kernel} mutableCopy];
        id<MTLLibrary> compiled = rn_finish_source_library(device, (id)compiledAIR, 0, recorded, &error);
        id<MTLFunction> recordedFunction = [compiled newFunctionWithName:kernel->name];
        id<MTLLibrary> diskClient = [device newLibraryWithURL:[NSURL fileURLWithPath:@(clientPath)] error:&error];
        assert(diskClient && !error && ![device newDynamicLibrary:diskClient error:&error] && error.code == MTLDynamicLibraryErrorUnsupported);
        id<MTLFunction> diskFunction = [diskClient newFunctionWithName:kernel->name];
        assert(diskFunction && recordedFunction);
        id<MTLCommandQueue> queue = (id)[[RedNaviMTLCommandQueue alloc] initWithDevice:device];
        id<MTLBuffer> output = [device newBufferWithLength:8 options:MTLResourceStorageModeShared];
        uint32_t *words = output.contents;
        if (!queue || !words) return 1;
        MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
        NSArray *preloads = @[@[], @[second], @[first, second], @[]];
        const uint32_t expected[] = {7, 13, 7, 7};
        for (NSUInteger i = 0; i < preloads.count; i++) {
            desc.computeFunction = i < 3 ? recordedFunction : diskFunction;
            desc.preloadedLibraries = preloads[i];
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithDescriptor:desc options:0 reflection:NULL error:&error];
            if (!pipeline || error) {
                fprintf(stderr, "native dynamic pipeline: %s\n", error.localizedDescription.UTF8String ?: "no pipeline");
                return 1;
            }
            words[0] = words[1] = 0xA5A5A5A5u;
            MTLCommandBufferStatus status = compute_grid_cb(queue, ^(id<MTLComputeCommandEncoder> encoder) {
                [encoder setComputePipelineState:pipeline];
                [encoder setBuffer:output offset:0 atIndex:0];
                [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            });
            if (status != MTLCommandBufferStatusCompleted || words[0] != expected[i] || words[1] != 0xA5A5A5A5u) {
                fprintf(stderr, "native dynamic pipeline %zu produced %u and guard %#x\n", (size_t)i, words[0], words[1]);
                return 1;
            }
        }
        puts("Metal native dynamic libraries: function and global imports produced 7, 13, 7, 7 through recorded, preloaded and disk dependencies: PASS");

        RedNaviMTLFunction *vertex = [RedNaviMTLFunction new], *fragment = [RedNaviMTLFunction new];
        vertex->name = @"dynamic_vertex";
        vertex->type = MTLFunctionTypeVertex;
        vertex->bitcode = kernel->bitcode;
        vertex->dev = device;
        fragment->name = @"dynamic_color";
        fragment->type = MTLFunctionTypeFragment;
        fragment->bitcode = kernel->bitcode;
        fragment->dev = device;
        fragment->libraryDependencies = @[first];
        MTLRenderPipelineDescriptor *render = [MTLRenderPipelineDescriptor new];
        render.vertexFunction = (id)vertex;
        render.vertexPreloadedLibraries = @[first];
        render.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        assert([device newRenderPipelineStateWithDescriptor:render error:&error] && !error);
        render.fragmentFunction = (id)fragment;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:16 height:16 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> texture = [device newTextureWithDescriptor:td];
        if (!texture) return 1;
        const uint32_t colors[] = {0xffff0000, 0xff0000ff, 0xff00ff00};
        for (unsigned route = 0; route < 3; route++) {
            render.vertexPreloadedLibraries = route == 2 ? @[second] : @[first];
            render.fragmentPreloadedLibraries = route == 0 ? @[] : @[second];
            id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:render error:&error];
            if (!pipeline || error) {
                fprintf(stderr, "native dynamic render pipeline: %s\n", error.localizedDescription.UTF8String ?: "no pipeline");
                return 1;
            }
            if (!metal_fetch_pass(queue, pipeline, texture, YES, 1, "dynamic render") ||
                !metal_fetch_read("dynamic render", texture, 0xff00ff00, colors[route])) return 1;
        }
        puts("Metal native render dynamic libraries: independent vertex and fragment link order verified by pixel readback: PASS");
        return 0;
    }
}

// Load the system's own metallib in place. Exercise QuartzCore's exact selector
// and verify a nonzero reduction; a placeholder PSO cannot pass this test.
static int quartzcore_luma_main(const char *path, const char *dir) {
    if (!rn_test_swiftshader_dir(dir)) return 2;
    setenv("RN_METAL_COMPUTE", "1", 1);
    alarm(30);
    @autoreleasepool {
        id<MTLDevice> dev = rn_test_metal3_device();
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@(path)] error:&error];
        MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
        desc.computeFunction = [lib newFunctionWithName:@"compute_average_luma"];
        SEL selector = NSSelectorFromString(@"newComputePipelineStateWithDescriptor:error:");
        if (!desc.computeFunction || ![dev respondsToSelector:selector]) {
            fprintf(stderr, "missing luma function or compute descriptor selector\n"); return 1;
        }
        typedef uintptr_t (*Build)(id, SEL, MTLComputePipelineDescriptor *, NSError **);
        id<MTLComputePipelineState> state = CFBridgingRelease((void *)((Build)objc_msgSend)(dev, selector, desc, &error));
        if (!state || error) { fprintf(stderr, "compute pipeline: %s\n", error.localizedDescription.UTF8String ?: "nil"); return 1; }
        MTLTextureDescriptor *texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:2 mipmapped:NO];
        texDesc.storageMode = MTLStorageModeShared;
        texDesc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> texture = [dev newTextureWithDescriptor:texDesc];
        id<MTLBuffer> out = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        if (!texture || !out.contents) return 1;
        uint32_t red[32];
        for (unsigned i = 0; i < 32; ++i) red[i] = 0xff0000ff;
        [texture replaceRegion:MTLRegionMake2D(0, 0, 16, 2) mipmapLevel:0 withBytes:red bytesPerRow:64];
        memset(out.contents, 0, 16);
        const struct { uint16_t origin[2], bounds[2]; uint32_t iterations, groups; uint8_t stride, level, pad[2]; }
            uniforms = {{0, 0}, {16, 2}, 1, 1, 1, 0, {0, 0}};
        id<MTLCommandQueue> q = (id)[[RedNaviMTLCommandQueue alloc] initWithDevice:dev];
        MTLCommandBufferStatus status = compute_grid_cb(q, ^(id<MTLComputeCommandEncoder> e) {
            [e setComputePipelineState:state];
            [e setBytes:&uniforms length:sizeof(uniforms) atIndex:0];
            [e setTexture:texture atIndex:0];
            [e setBuffer:out offset:0 atIndex:2];
            [e setThreadgroupMemoryLength:4 * 16 atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
        });
        const float *v = out.contents;
        if (status != MTLCommandBufferStatusCompleted || v[0] != 32 || v[1] != 0 || v[2] != 0 || v[3] != 32) {
            fprintf(stderr, "luma reduction: status %lu, got {%g,%g,%g,%g}\n", (unsigned long)status, v[0], v[1], v[2], v[3]); return 1;
        }
        puts("QuartzCore compute_average_luma: real pipeline and 32-pixel reduction passed (SwiftShader)");
        return 0;
    }
}

@protocol RNMetal3TestSurfaceProtocol
- (void)sendTextureHandle:(MTLSharedTextureHandle *)handle reply:(void (^)(MTLSharedTextureHandle *))reply;
@end

@interface RNMetal3TestSurfaceServer : NSObject <NSXPCListenerDelegate, RNMetal3TestSurfaceProtocol>
@end
@implementation RNMetal3TestSurfaceServer
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection {
    (void)listener;
    connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:@protocol(RNMetal3TestSurfaceProtocol)];
    connection.exportedObject = self;
    [connection resume];
    return YES;
}
- (void)sendTextureHandle:(MTLSharedTextureHandle *)handle reply:(void (^)(MTLSharedTextureHandle *))reply {
    reply(handle);
}
@end

static void test_metal_shared_texture(void) {
    id<MTLDevice> device = rn_test_metal3_device();
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:4 height:4 mipmapped:NO];
    RedNaviMTLTexture *texture = (id)[device newSharedTextureWithDescriptor:desc];
    assert(texture && [texture isShareable]);
    [texture setLabel:@"shared fixture"];
    MTLSharedTextureHandle *handle = [texture newSharedTextureHandle];
    assert(handle && handle.device == device && [handle.label isEqualToString:@"shared fixture"]);
    assert(!rn_mtl3_new_shared_texture_from_handle((id)[RNMetal3TestDevice new], handle));

    NSXPCListener *listener = [NSXPCListener anonymousListener];
    RNMetal3TestSurfaceServer *server = [RNMetal3TestSurfaceServer new];
    listener.delegate = server;
    [listener resume];
    NSXPCConnection *client = [[NSXPCConnection alloc] initWithListenerEndpoint:listener.endpoint];
    client.remoteObjectInterface = [NSXPCInterface interfaceWithProtocol:@protocol(RNMetal3TestSurfaceProtocol)];
    [client resume];

    __block MTLSharedTextureHandle *decoded;
    __block NSError *transportError;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    id<RNMetal3TestSurfaceProtocol> peer = [client remoteObjectProxyWithErrorHandler:^(NSError *error) {
        transportError = error;
        dispatch_semaphore_signal(done);
    }];
    [peer sendTextureHandle:handle reply:^(MTLSharedTextureHandle *result) {
        decoded = result;
        dispatch_semaphore_signal(done);
    }];
    assert(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC)));
    if (transportError) fprintf(stderr, "shared texture XPC: %s\n", transportError.localizedDescription.UTF8String);
    assert(decoded && !transportError && [decoded.label isEqualToString:handle.label]);
    RedNaviMTLTexture *opened = (id)[device newSharedTextureWithHandle:decoded];
    assert(opened && [opened isShareable] && IOSurfaceGetID(opened->surf) == IOSurfaceGetID(texture->surf));

    uint32_t pixel = 0xff770419, read = 0;
    MTLRegion region = MTLRegionMake2D(0, 0, 1, 1);
    [texture replaceRegion:region mipmapLevel:0 withBytes:&pixel bytesPerRow:sizeof(pixel)];
    [opened getBytes:&read bytesPerRow:sizeof(read) fromRegion:region mipmapLevel:0];
    assert(read == pixel);
    [client invalidate];
    [listener invalidate];
    puts("Shared texture handle XPC round trip and pixel visibility: PASS");
}

#if __has_include(<Metal/MTLResidencySet.h>)
API_AVAILABLE(macos(15.0))
static void test_metal3_residency(void) {
    id<MTLDevice> device = (id)[NSObject new];
    RedNaviMTLResidencySet *set = [[RedNaviMTLResidencySet alloc] initWithDevice:device label:@"residency" capacity:4];
    RedNaviMTLBuffer *buffer = [RedNaviMTLBuffer new];
    buffer->dev = device;
    buffer->len = 128;
    [set addAllocation:(id)buffer];
    [set addAllocation:(id)buffer];
    assert(set.allocationCount == 1 && set.allocatedSize == 0);
    [set commit];
    assert(set.allocatedSize == 128 && [set containsAllocation:(id)buffer]);
    NSArray *generation = [set committedSnapshots];
    [set removeAllocation:(id)buffer]; // Editing pending membership must not edit the committed generation.
    assert(!set.allocationCount && [generation.firstObject isEqual:@[buffer]] && [set committedSnapshots] == generation);
    [set requestResidency];
    assert([set isResident]);
    [set endResidency];
    assert(![set isResident]);

    RedNaviMTLCommandQueue *queue = [[RedNaviMTLCommandQueue alloc] initWithDevice:device];
    [queue addResidencySet:set];
    dispatch_queue_t worker = dispatch_queue_create("org.rednavi.test.residency", DISPATCH_QUEUE_SERIAL);
    RNHostCommand *cmd = [[RNHostCommand alloc] initWithQueue:(id)queue device:device executionQueue:worker handlers:worker];
    cmd->finish = dispatch_semaphore_create(0);
    [cmd useResidencySet:set];
    [cmd commit];
    [cmd waitUntilScheduled];
    [queue removeResidencySet:set];
    [set removeAllAllocations];
    assert(set.allocatedSize == 128 && set.allocationCount == 0);
    [set commit];
    assert(set.allocatedSize == 0 && cmd->residencySnapshots.count == 1 &&
           [cmd->residencySnapshots.firstObject isEqual:@[buffer]]);
    dispatch_semaphore_signal(cmd->finish);
    [cmd waitUntilCompleted];
    assert(!cmd->residencySnapshots);
    puts("Metal 3 residency commit, deduplication and in-flight allocation lifetime: PASS");
}
#endif

#if __has_include(<Metal/MTLIOCommandQueue.h>)
API_AVAILABLE(macos(13.0))
static NSURL *rn_test_io_file(NSURL *dir, NSData *data, NSInteger method) {
    NSURL *url = [dir URLByAppendingPathComponent:[NSString stringWithFormat:@"file-%ld", (long)method]];
    if (method < 0) {
        assert([data writeToURL:url atomically:YES]);
    } else {
        MTLIOCompressionContext compressor = MTLIOCreateCompressionContext(url.fileSystemRepresentation, method, 4096);
        assert(compressor);
        MTLIOCompressionContextAppendData(compressor, data.bytes, data.length);
        assert(MTLIOFlushAndDestroyCompressionContext(compressor) == MTLIOCompressionStatusComplete);
    }
    return url;
}

API_AVAILABLE(macos(13.0))
static void test_metal_io(BOOL upload) {
    char scratch[] = "/tmp/rednavi-metal-io.XXXXXX";
    assert(mkdtemp(scratch));
    NSURL *dir = [NSURL fileURLWithPath:[NSString stringWithUTF8String:scratch] isDirectory:YES];
    id<MTLDevice> device = upload ? rn_test_metal3_device() : (id)[NSObject new];
    MTLIOCommandQueueDescriptor *desc = [MTLIOCommandQueueDescriptor new];
    desc.type = MTLIOCommandQueueTypeConcurrent;
    NSError *creationError = nil;
    RedNaviMTLIOQueue *queue = upload ? (id)[device newIOCommandQueueWithDescriptor:desc error:&creationError] :
        [[RedNaviMTLIOQueue alloc] initWithDevice:device descriptor:desc];
    assert(queue && !creationError);
    NSMutableData *data = [NSMutableData dataWithLength:10421];
    uint8_t *source = data.mutableBytes;
    // Mix compressible chunks with a chunk the writer should store verbatim.
    memset(source, 0x62, data.length);
    uint32_t random = 17;
    for (unsigned i = 4096; i < 8192; i++) {
        random ^= random << 13; random ^= random >> 17; random ^= random << 5;
        source[i] = (uint8_t)random;
    }
    for (NSInteger method = -1; method <= MTLIOCompressionMethodLZBitmap; method++) {
        NSURL *url = rn_test_io_file(dir, data, method);
        if (method == MTLIOCompressionMethodZlib) {
            // The platform writer leaves these bytes untouched on both
            // compressed and raw chunks. Always exercise nonzero padding.
            NSMutableData *fileBytes = [NSMutableData dataWithContentsOfURL:url];
            assert(fileBytes.length >= 24 + 3 * 24);
            for (unsigned i = 0; i < 3; i++)
                memset((uint8_t *)fileBytes.mutableBytes + 24 + i * 24 + 1, 0xbe, 7);
            assert([fileBytes writeToURL:url atomically:YES]);
        }
        NSError *error = nil;
        id<MTLIOFileHandle> file;
        if (!upload) file = [[RedNaviMTLIOFile alloc] initWithDevice:device URL:url compression:method error:&error];
        else if (method == -1) file = [device newIOFileHandleWithURL:url error:&error];
        else file = [device newIOFileHandleWithURL:url compressionMethod:method error:&error];
        assert(file && !error);
        uint8_t bytes[6281];
        id<MTLIOCommandBuffer> cmd = [queue commandBuffer];
        [cmd loadBytes:bytes size:sizeof(bytes) sourceHandle:file sourceHandleOffset:4070];
        dispatch_semaphore_t called = dispatch_semaphore_create(0);
        [cmd addCompletedHandler:^(id<MTLIOCommandBuffer> completed) {
            if (completed.error) fprintf(stderr, "Metal I/O method %ld: %s\n", (long)method, completed.error.description.UTF8String);
            assert(completed.status == MTLIOStatusComplete && !completed.error);
            dispatch_semaphore_signal(called);
        }];
        [cmd commit];
        [cmd waitUntilCompleted];
        assert(dispatch_semaphore_wait(called, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)) == 0);
        assert(!memcmp(bytes, source + 4070, sizeof(bytes)));

        cmd = [queue commandBuffer];
        [cmd loadBytes:bytes size:100 sourceHandle:file sourceHandleOffset:data.length - 50];
        [cmd commit];
        [cmd waitUntilCompleted];
        assert(cmd.status == MTLIOStatusError && cmd.error);

        if (upload && method == MTLIOCompressionMethodLZ4) {
            RedNaviMTLBuffer *buffer = [[RedNaviMTLBuffer alloc] initWithDevice:device length:64 options:MTLResourceStorageModePrivate];
            RedNaviMTLBuffer *readback = [[RedNaviMTLBuffer alloc] initWithDevice:device length:64 options:MTLResourceStorageModeShared];
            RedNaviMTLBuffer *status = [[RedNaviMTLBuffer alloc] initWithDevice:device length:4 options:MTLResourceStorageModeShared];
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:4 height:4 mipmapped:NO];
            td.storageMode = MTLStorageModePrivate;
            RedNaviMTLTexture *texture = [[RedNaviMTLTexture alloc] initWithDevice:device descriptor:td];
            assert(buffer && readback && status && texture);
            assert(!rn_vk_supports_buffer_address(rn_vk_shared()) ||
                   ([buffer gpuAddress] != 0 && [readback gpuAddress] != 0 && [buffer gpuAddress] != [readback gpuAddress]));
            cmd = [queue commandBuffer];
            [cmd loadBuffer:(id)buffer offset:0 size:64 sourceHandle:file sourceHandleOffset:4079];
            [cmd addBarrier];
            [cmd loadTexture:(id)texture slice:0 level:0 size:MTLSizeMake(4, 4, 1)
                  sourceBytesPerRow:16 sourceBytesPerImage:0 destinationOrigin:MTLOriginMake(0, 0, 0)
                  sourceHandle:file sourceHandleOffset:4184];
            [cmd copyStatusToBuffer:(id)status offset:0];
            [cmd commit];
            [cmd waitUntilCompleted];
            if (cmd.error) fprintf(stderr, "Metal I/O upload: %s\n", cmd.error.localizedDescription.UTF8String);
            assert(cmd.status == MTLIOStatusComplete && *(uint32_t *)[status contents] == MTLIOStatusComplete);

            id<MTLCommandBuffer> copy = [queue->blitQueue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [copy blitCommandEncoder];
            [blit copyFromBuffer:(id)buffer sourceOffset:0 toBuffer:(id)readback destinationOffset:0 size:64];
            [blit endEncoding];
            [copy commit]; [copy waitUntilCompleted];
            assert(copy.status == MTLCommandBufferStatusCompleted && !memcmp([readback contents], source + 4079, 64));

            copy = [queue->blitQueue commandBuffer];
            blit = [copy blitCommandEncoder];
            [blit copyFromTexture:(id)texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(4, 4, 1) toBuffer:(id)readback destinationOffset:0
               destinationBytesPerRow:16 destinationBytesPerImage:0];
            [blit endEncoding];
            [copy commit]; [copy waitUntilCompleted];
            assert(copy.status == MTLCommandBufferStatusCompleted && !memcmp([readback contents], source + 4184, 64));
        }
    }

    RedNaviMTLSharedEvent *event = [[RedNaviMTLSharedEvent alloc] initLocalWithDevice:device];
    RedNaviMTLSharedEvent *result = [[RedNaviMTLSharedEvent alloc] initLocalWithDevice:device];
    id<MTLIOCommandBuffer> first = [queue commandBuffer];
    [first waitForEvent:(id)event value:1];
    [first enqueue];
    [queue enqueueBarrier];
    id<MTLIOCommandBuffer> after = [queue commandBuffer];
    [after signalEvent:(id)result value:1];
    [after commit];
    [first commit];
    assert(![result waitFor:1 timeoutMS:30]);
    [first tryCancel];
    [after waitUntilCompleted];
    assert(first.status == MTLIOStatusCancelled && [result waitFor:1 timeoutMS:0]);

    id<MTLIOCommandBuffer> waiting = [queue commandBuffer], signaling = [queue commandBuffer];
    [waiting waitForEvent:(id)event value:2];
    [signaling signalEvent:(id)event value:2];
    [waiting commit]; [signaling commit];
    [waiting waitUntilCompleted];
    assert(waiting.status == MTLIOStatusComplete);
    assert([[NSFileManager defaultManager] removeItemAtURL:dir error:NULL]);
    puts(upload ? "Metal I/O Vulkan upload: PASS" : "Metal I/O raw, five codecs, EOF, barriers, events and cancellation: PASS");
}
#endif

static void test_icb_contract(void) {
    id<MTLDevice> device = (id)[NSObject new];
    MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
    desc.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeConcurrentDispatch;
    assert(![[RedNaviMTLIndirectCommandBuffer alloc] initWithDevice:device descriptor:desc size:2 options:0]);
    desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    desc.inheritPipelineState = YES;
    desc.inheritBuffers = YES;
    RedNaviMTLIndirectCommandBuffer *icb = [[RedNaviMTLIndirectCommandBuffer alloc]
        initWithDevice:device descriptor:desc size:2 options:0];
    assert(icb && icb.size == 2 && icb.device == device);
    id<MTLIndirectComputeCommand> oldHandle = [icb indirectComputeCommandAtIndex:1];
    [oldHandle concurrentDispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(3, 1, 1)];
    NSArray *snapshot = [icb snapshot:NSMakeRange(0, 2)];
    [oldHandle reset];
    [oldHandle concurrentDispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    assert(snapshot[0] == [NSNull null] && ((RNICBCommand *)snapshot[1])->state.grid.width == 2);
    RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:device executionQueue:nil handlers:nil];
    id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
    [encoder executeCommandsInBuffer:icb withRange:NSMakeRange(NSUIntegerMax, 2)];
    assert(cb.status == MTLCommandBufferStatusError && !cb->records.count);
    puts("Indirect command slot validation, reset, and immutable snapshot: PASS");
}

static BOOL rn_icb_commit_test(id<MTLCommandBuffer> cb, const char *label) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted) return YES;
    fprintf(stderr, "%s: %s\n", label, cb.error.localizedDescription.UTF8String ?: "command failed");
    return NO;
}

static BOOL rn_icb_check_grid(id<MTLBuffer> buffer, unsigned width, unsigned height) {
    const uint32_t *words = buffer.contents;
    for (unsigned i = 0; i < 80; i++) {
        const unsigned x = i % 8, y = i / 8;
        const uint32_t want = x < width && y < height ? 100 * y + x + 1 : UINT32_C(0xa5a5a5a5);
        if (words[i] != want) {
            fprintf(stderr, "ICB grid %ux%u: word %u was %#x, expected %#x\n", width, height, i, words[i], want);
            return NO;
        }
    }
    return YES;
}

static int metal_icb_main(const char *gridPath, const char *vertexPath, const char *fragmentPath, const char *dir) {
    if (!rn_test_swiftshader_dir(dir)) return 2;
    setenv("RN_METAL_COMPUTE", "1", 1);
    alarm(30);
    @autoreleasepool {
        id<MTLDevice> device = rn_test_metal3_device();
        id<MTLCommandQueue> queue = (id)[[RedNaviMTLCommandQueue alloc] initWithDevice:device];
        NSData *gridBits = [NSData dataWithContentsOfFile:@(gridPath)];
        RedNaviMTLFunction *stamp = [RedNaviMTLFunction new], *rangeFn = [RedNaviMTLFunction new];
        stamp->name = @"grid_stamp"; stamp->bitcode = gridBits; stamp->type = MTLFunctionTypeKernel; stamp->dev = device;
        rangeFn->name = @"indirect_counts"; rangeFn->bitcode = gridBits; rangeFn->type = MTLFunctionTypeKernel; rangeFn->dev = device;
        NSError *error = nil;
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = (id)stamp;
        id<MTLComputePipelineState> ordinary = [device newComputePipelineStateWithDescriptor:cd options:0 reflection:NULL error:&error];
        assert(ordinary && !error && !ordinary.supportIndirectCommandBuffers);
        cd.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithDescriptor:cd options:0 reflection:NULL error:&error];
        id<MTLComputePipelineState> rangePipeline = [device newComputePipelineStateWithFunction:(id)rangeFn error:&error];
        assert(pipeline && rangePipeline && !error && pipeline.supportIndirectCommandBuffers && !ordinary.supportIndirectCommandBuffers);
        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
        d.maxKernelBufferBindCount = 1;
        d.inheritPipelineState = NO;
        d.inheritBuffers = NO;
        id<MTLIndirectCommandBuffer> source = [device newIndirectCommandBufferWithDescriptor:d maxCommandCount:6 options:0];
        id<MTLIndirectCommandBuffer> dest = [device newIndirectCommandBufferWithDescriptor:d maxCommandCount:5 options:0];
        id<MTLBuffer> a = [device newBufferWithLength:80 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b = [device newBufferWithLength:80 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> rangeBuffer = [device newBufferWithLength:16 options:MTLResourceStorageModePrivate];
        assert(source && dest && a && b && rangeBuffer && !rangeBuffer.contents);
        void (^recordSlots)(void) = ^{
            id<MTLIndirectComputeCommand> first = [source indirectComputeCommandAtIndex:2];
            [first setComputePipelineState:pipeline];
            [first setKernelBuffer:a offset:0 atIndex:0];
            [first concurrentDispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
            id<MTLIndirectComputeCommand> last = [source indirectComputeCommandAtIndex:4];
            [last setComputePipelineState:pipeline];
            [last setKernelBuffer:b offset:0 atIndex:0];
            [last setBarrier];
            [last concurrentDispatchThreads:MTLSizeMake(5, 3, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        };
        void (^resetOutput)(void) = ^{ memset(a.contents, 0xa5, a.length); memset(b.contents, 0xa5, b.length); };
        resetOutput();
        recordSlots();
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyIndirectCommandBuffer:source sourceRange:NSMakeRange(2, 3) destination:dest destinationIndex:1];
        [blit resetCommandsInBuffer:source withRange:NSMakeRange(0, source.size)];
        [blit optimizeIndirectCommandBuffer:dest withRange:NSMakeRange(1, 3)];
        [blit endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce executeCommandsInBuffer:dest withRange:NSMakeRange(0, dest.size)];
        [ce endEncoding];
        if (!rn_icb_commit_test(cb, "ICB copy and execute") || !rn_icb_check_grid(a, 4, 4) || !rn_icb_check_grid(b, 5, 3)) return 1;

        resetOutput();
        cb = [queue commandBuffer];
        ce = [cb computeCommandEncoder];
        [ce executeCommandsInBuffer:source withRange:NSMakeRange(0, source.size)];
        [ce endEncoding];
        if (!rn_icb_commit_test(cb, "ICB after reset") || !rn_icb_check_grid(a, 0, 0) || !rn_icb_check_grid(b, 0, 0)) return 1;

        recordSlots();
        cb = [queue commandBuffer];
        ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:rangePipeline];
        [ce setBuffer:rangeBuffer offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce executeCommandsInBuffer:source indirectBuffer:rangeBuffer indirectBufferOffset:4];
        [ce endEncoding];
        if (!rn_icb_commit_test(cb, "ICB GPU-selected compute range") || !rn_icb_check_grid(a, 4, 4) || !rn_icb_check_grid(b, 5, 3)) return 1;

        resetOutput();
        cb = [queue commandBuffer];
        blit = [cb blitCommandEncoder];
        [blit fillBuffer:rangeBuffer range:NSMakeRange(0, 16) value:0xff];
        [blit endEncoding];
        ce = [cb computeCommandEncoder];
        [ce executeCommandsInBuffer:source indirectBuffer:rangeBuffer indirectBufferOffset:4];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        assert(cb.status == MTLCommandBufferStatusError &&
               [cb.error.localizedDescription containsString:@"out-of-bounds"]);
        if (!rn_icb_check_grid(a, 0, 0) || !rn_icb_check_grid(b, 0, 0)) return 1;

        cb = [queue commandBuffer];
        ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:rangePipeline];
        [ce setBuffer:rangeBuffer offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];
        if (!rn_icb_commit_test(cb, "ICB render range producer")) return 1;

        RedNaviMTLFunction *vert = [RedNaviMTLFunction new], *frag = [RedNaviMTLFunction new];
        vert->name = @"fetch_vertex"; vert->type = MTLFunctionTypeVertex; vert->dev = device;
        vert->bitcode = [NSData dataWithContentsOfFile:@(vertexPath)];
        frag->name = @"fetch_rotate"; frag->type = MTLFunctionTypeFragment; frag->dev = device;
        frag->bitcode = [NSData dataWithContentsOfFile:@(fragmentPath)];
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = (id)vert; rd.fragmentFunction = (id)frag;
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        rd.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> renderPipeline = [device newRenderPipelineStateWithDescriptor:rd error:&error];
        if (!renderPipeline || error || !renderPipeline.supportIndirectCommandBuffers) {
            fprintf(stderr, "ICB render pipeline: %s\n", error.localizedDescription.UTF8String ?: "pipeline missing");
            return 1;
        }
        d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
        d.inheritPipelineState = YES;
        d.inheritBuffers = YES;
        id<MTLIndirectCommandBuffer> draws = [device newIndirectCommandBufferWithDescriptor:d maxCommandCount:5 options:0];
        id<MTLBuffer> indices = [device newBufferWithLength:6 options:MTLResourceStorageModeShared];
        assert(draws && indices.contents);
        memcpy(indices.contents, (uint16_t[]){0, 1, 2}, 6);
        id<MTLIndirectRenderCommand> draw = [draws indirectRenderCommandAtIndex:2];
        [draw drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:indices
                  indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        [[draws indirectRenderCommandAtIndex:4] drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0
                                                    vertexCount:3 instanceCount:1 baseInstance:0];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:16 height:16 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        assert(target);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:pass];
        [re setRenderPipelineState:renderPipeline];
        [re setScissorRect:(MTLScissorRect){1, 12, 2, 2}];
        [re executeCommandsInBuffer:draws indirectBuffer:rangeBuffer indirectBufferOffset:4];
        [re endEncoding];
        if (!rn_icb_commit_test(cb, "ICB GPU-selected render range") ||
            !metal_fetch_read("ICB indexed and direct draws", target, 0xff00ff00, 0xff0000ff)) return 1;
        puts("Metal ICB: ordered copy/reset, private GPU-selected ranges, exact compute words and indexed render pixels: PASS");
        return 0;
    }
}

static int metal_archive_main(const char *gridPath, const char *vertexPath, const char *fragmentPath, const char *dir) {
    if (!rn_test_swiftshader_dir(dir)) return 2;
    setenv("RN_METAL_COMPUTE", "1", 1);
    alarm(30);
    @autoreleasepool {
        id<MTLDevice> device = rn_test_metal3_device();
        char tmp[] = "/tmp/rednavi-pipeline-archive.XXXXXX";
        assert(mkdtemp(tmp));
        NSURL *group = [NSURL fileURLWithPath:@(tmp) isDirectory:YES];
        NSURL *path = [group URLByAppendingPathComponent:@"compiled.rnarchive"];
        NSError *error = nil;
        MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new];
        id<MTLBinaryArchive> archive = [device newBinaryArchiveWithDescriptor:ad error:&error];
        if (!archive || error) {
            fprintf(stderr, "archive creation: %s\n", error.localizedDescription.UTF8String ?: "no archive");
            return 1;
        }

        RedNaviMTLFunction *stamp = [RedNaviMTLFunction new];
        stamp->name = @"grid_stamp"; stamp->type = MTLFunctionTypeKernel; stamp->dev = device;
        stamp->bitcode = [NSData dataWithContentsOfFile:@(gridPath)];
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = (id)stamp;
        cd.binaryArchives = @[archive];
        const MTLPipelineOption strict = MTLPipelineOptionFailOnBinaryArchiveMiss;
        MTLMeshRenderPipelineDescriptor *mesh = [MTLMeshRenderPipelineDescriptor new];
        MTLTileRenderPipelineDescriptor *tile = [MTLTileRenderPipelineDescriptor new];
        mesh.binaryArchives = tile.binaryArchives = @[archive];
        assert(![device newRenderPipelineStateWithMeshDescriptor:mesh options:strict reflection:NULL error:&error] &&
            [error.domain isEqualToString:MTLBinaryArchiveDomain]);
        error = nil;
        assert(![device newRenderPipelineStateWithTileDescriptor:tile options:strict reflection:NULL error:&error] &&
            [error.domain isEqualToString:MTLBinaryArchiveDomain]);
        error = nil;
        assert(![device newComputePipelineStateWithDescriptor:cd options:strict reflection:NULL error:&error] &&
               [error.domain isEqualToString:MTLBinaryArchiveDomain]);
        if (![archive addComputePipelineFunctionsWithDescriptor:cd error:&error] || error) {
            fprintf(stderr, "archive compute addition: %s\n", error.localizedDescription.UTF8String ?: "no archive pipeline");
            return 1;
        }
        assert([archive addComputePipelineFunctionsWithDescriptor:cd error:&error] && !error);

        RedNaviMTLFunction *vertex = [RedNaviMTLFunction new], *fragment = [RedNaviMTLFunction new];
        vertex->name = @"fetch_vertex"; vertex->type = MTLFunctionTypeVertex; vertex->dev = device;
        vertex->bitcode = [NSData dataWithContentsOfFile:@(vertexPath)];
        fragment->name = @"fetch_rotate"; fragment->type = MTLFunctionTypeFragment; fragment->dev = device;
        fragment->bitcode = [NSData dataWithContentsOfFile:@(fragmentPath)];
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
        rd.vertexFunction = (id)vertex; rd.fragmentFunction = (id)fragment;
        rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        if (![archive addRenderPipelineFunctionsWithDescriptor:rd error:&error] || error ||
            ![archive serializeToURL:path error:&error] || error) {
            fprintf(stderr, "archive render addition or serialization: %s\n", error.localizedDescription.UTF8String ?: "archive missing");
            return 1;
        }
        cd.binaryArchives = nil;
        archive = nil;
        ad.url = path;
        archive = [device newBinaryArchiveWithDescriptor:ad error:&error];
        if (!archive || error) {
            fprintf(stderr, "archive reopen: %s\n", error.localizedDescription.UTF8String ?: "archive missing");
            return 1;
        }

        cd.binaryArchives = @[archive];
        cd.label = @"Labels do not change the archive key";
        id<MTLComputePipelineState> cp = [device newComputePipelineStateWithDescriptor:cd options:strict reflection:NULL error:&error];
        if (!cp || error) {
            fprintf(stderr, "archive compute hit: %s\n", error.localizedDescription.UTF8String ?: "no pipeline");
            return 1;
        }
        cd.supportIndirectCommandBuffers = YES;
        assert(![device newComputePipelineStateWithDescriptor:cd options:strict reflection:NULL error:&error] && error);
        assert([device newComputePipelineStateWithDescriptor:cd options:0 reflection:NULL error:&error] && !error);

        id<MTLCommandQueue> queue = (id)[[RedNaviMTLCommandQueue alloc] initWithDevice:device];
        id<MTLBuffer> output = [device newBufferWithLength:80 * 4 options:MTLResourceStorageModeShared];
        assert(output.contents);
        memset(output.contents, 0xa5, output.length);
        if (compute_grid_cb(queue, ^(id<MTLComputeCommandEncoder> ce) {
            [ce setComputePipelineState:cp];
            [ce setBuffer:output offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
        }) != MTLCommandBufferStatusCompleted || !rn_icb_check_grid(output, 4, 4)) return 1;

        rd.binaryArchives = @[archive];
        id<MTLRenderPipelineState> rp = [device newRenderPipelineStateWithDescriptor:rd options:strict reflection:NULL error:&error];
        if (!rp || error) {
            fprintf(stderr, "archive render hit: %s\n", error.localizedDescription.UTF8String ?: "no pipeline");
            return 1;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                   width:16 height:16 mipmapped:NO];
        td.storageMode = MTLStorageModeShared; td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        if (!target || !metal_fetch_pass(queue, rp, target, YES, 1, "archive render") ||
            !metal_fetch_read("archive render", target, 0xff00ff00, 0xffff0000)) return 1;

        NSMutableDictionary *corrupt = [NSPropertyListSerialization
            propertyListWithData:[NSData dataWithContentsOfURL:path] options:NSPropertyListMutableContainers
            format:NULL error:&error];
        NSMutableData *bytes = [corrupt[@"pipelineCache"] mutableCopy];
        assert(bytes.length);
        ((uint8_t *)bytes.mutableBytes)[0] ^= 1;
        corrupt[@"pipelineCache"] = bytes;
        NSData *file = [NSPropertyListSerialization dataWithPropertyList:corrupt format:NSPropertyListBinaryFormat_v1_0 options:0 error:&error];
        assert(file && [file writeToURL:path atomically:YES]);
        assert(![device newBinaryArchiveWithDescriptor:ad error:&error] && error.code == MTLBinaryArchiveErrorInvalidFile);
        assert([[NSFileManager defaultManager] removeItemAtURL:group error:NULL]);
        puts("Metal binary archive: compute and render add/reopen, strict miss, exact GPU readback and corruption refusal: PASS");
        return 0;
    }
}

static void test_metal3_full_features(void) {
    // 1. Visible & Intersection Function Tables (FunctionTableWords layout)
    RedNaviMTLFunctionHandle *h0 = [[RedNaviMTLFunctionHandle alloc] initWithDevice:nil name:@"fn0" specializedName:nil
        type:MTLFunctionTypeVisible word:2 sha256:NULL];
    RedNaviMTLFunctionHandle *h1 = [[RedNaviMTLFunctionHandle alloc] initWithDevice:nil name:@"fn1" specializedName:nil
        type:MTLFunctionTypeIntersection word:3 sha256:NULL];
    assert(h0 && h1 && h0.functionType == MTLFunctionTypeVisible && [h0.name isEqualToString:@"fn0"]);
    RedNaviMTLVisibleFunctionTable *vft = [[RedNaviMTLVisibleFunctionTable alloc] initWithDevice:nil functionCount:4];
    assert(vft && vft.tableWordCount == 6);
    [vft setFunction:h0 atIndex:1];
    const uint32_t *vw = [vft tableWords];
    assert(vw[0] == 1u && vw[1] == 4u && vw[2] == 0u && vw[3] == 2u);
    RedNaviMTLIntersectionFunctionTable *ift = [[RedNaviMTLIntersectionFunctionTable alloc] initWithDevice:nil functionCount:3];
    assert(ift && ift.tableWordCount == 5);
    [ift setOpaqueTriangleIntersectionFunctionWithSignature:MTLIntersectionFunctionSignatureTriangleData atIndex:0];
    [ift setFunction:h1 atIndex:2];
    const uint32_t *iw = [ift tableWords];
    assert(iw[0] == 1u && iw[1] == 3u && iw[2] == 1u && iw[3] == 0u && iw[4] == 3u);

    assert(vft.allocatedSize == 6 * sizeof(uint32_t));
    assert(ift.allocatedSize == (5 + 2 * RN_MTL_MAX_BUFFERS) * sizeof(uint32_t));
    assert(![vft isKindOfClass:[RedNaviMTLIntersectionFunctionTable class]]);
    assert(![ift isKindOfClass:[RedNaviMTLVisibleFunctionTable class]]);
    assert([vft conformsToProtocol:@protocol(MTLVisibleFunctionTable)]);
    assert([ift conformsToProtocol:@protocol(MTLIntersectionFunctionTable)]);
    id<MTLFunctionHandle> __unsafe_unretained emptyHandles[2] = {nil, nil};
    [vft setFunctions:emptyHandles withRange:NSMakeRange(1, 2)];
    [ift setFunction:h0 atIndex:3]; // must not overwrite the first buffer address
    assert(vw[3] == 0 && iw[5] == 0 && iw[6] == 0);
    [ift makeAliasable];
    assert(ift.isAliasable && !vft.isAliasable);

    // 2. Ray Tracing Acceleration Structures & Descriptor Translation
    MTLAccelerationStructureTriangleGeometryDescriptor *tri = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    tri.triangleCount = 12;
    tri.vertexStride = 12;
    tri.opaque = YES;
    MTLPrimitiveAccelerationStructureDescriptor *primDesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    primDesc.geometryDescriptors = @[tri];
    MTLAccelerationStructureSizes sz = rn_mtl_accel_sizes_for_desc(primDesc);
    assert(sz.accelerationStructureSize >= 256 && sz.buildScratchBufferSize >= 256);
    RedNaviMTLAccelerationStructure *blas = [[RedNaviMTLAccelerationStructure alloc] initWithDevice:nil size:sz.accelerationStructureSize kind:0];
    assert(blas && blas.size >= 256 && blas.gpuResourceID._impl != 0);
    MTLInstanceAccelerationStructureDescriptor *instDesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
    instDesc.instanceCount = 2;
    instDesc.instancedAccelerationStructures = @[blas];
    rn_vk_accel_build_desc vkDesc;
    rn_vk_accel_geom *geoms = NULL;
    uint64_t *blasAddrs = NULL;
    uint64_t primTotal = 0;
    assert(rn_mtl_translate_accel_desc(instDesc, NO, &vkDesc, &geoms, &blasAddrs, &primTotal));
    assert(vkDesc.is_tlas == 1 && vkDesc.ngeoms == 1 && primTotal == 2 && geoms[0].nblas_addrs == 1);
    free(geoms); free(blasAddrs);

    // 3. GPU-Written / Ray-Tracing / Patch / Mesh Indirect Command Buffer
    MTLIndirectCommandBufferDescriptor *icbDesc = [MTLIndirectCommandBufferDescriptor new];
    icbDesc.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawPatches | (MTLIndirectCommandType)(1u << 7);
    icbDesc.inheritPipelineState = YES;
    icbDesc.inheritBuffers = YES;
    if (@available(macOS 13.0, *)) icbDesc.supportRayTracing = YES;
    RedNaviMTLIndirectCommandBuffer *icb = [[RedNaviMTLIndirectCommandBuffer alloc] initWithDevice:nil descriptor:icbDesc size:4 options:MTLResourceStorageModeShared];
    assert(icb && icb.gpuResourceID._impl != 0);
    id<MTLIndirectRenderCommand> rcmd = [icb indirectRenderCommandAtIndex:0];
    [rcmd drawMeshThreadgroups:MTLSizeMake(4, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(32, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(32, 1, 1)];
    RNICBSnapshot *snap = [icb activeSnapshot:NSMakeRange(0, 4)];
    assert(snap->activeCommands.count == 1 && snap->activeCommands[0]->state.grid.width == 4);

    // 4. Sparse Textures, Region Conversions & Resource State Encoder
    MTLSize tileSz = rn_mtl_sparse_tile_size(MTLTextureType2D, MTLPixelFormatBGRA8Unorm, 1, 65536u);
    assert(tileSz.width == 128 && tileSz.height == 128 && tileSz.depth == 1);
    MTLRegion pr = MTLRegionMake2D(64, 64, 192, 192), trOut, trIn, prBack;
    rn_mtl_convert_sparse_pixel_regions(&pr, &trOut, tileSz, MTLSparseTextureRegionAlignmentModeOutward, 1);
    assert(trOut.origin.x == 0 && trOut.origin.y == 0 && trOut.size.width == 2 && trOut.size.height == 2);
    rn_mtl_convert_sparse_pixel_regions(&pr, &trIn, tileSz, MTLSparseTextureRegionAlignmentModeInward, 1);
    assert(trIn.origin.x == 1 && trIn.origin.y == 1 && trIn.size.width == 1 && trIn.size.height == 1);
    rn_mtl_convert_sparse_tile_regions(&trOut, &prBack, tileSz, 1);
    assert(prBack.size.width == 256 && prBack.size.height == 256);
    MTLHeapDescriptor *shd = [MTLHeapDescriptor new];
    shd.type = MTLHeapTypeSparse;
    shd.storageMode = MTLStorageModePrivate;
    shd.size = 1024 * 1024;
    RedNaviMTLHeap *sparseHeap = [[RedNaviMTLHeap alloc] initWithDevice:nil descriptor:shd];
    assert(sparseHeap && sparseHeap.type == MTLHeapTypeSparse);
    MTLTextureDescriptor *std = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512 height:512 mipmapped:YES];
    std.storageMode = MTLStorageModePrivate;
    id<MTLTexture> sparseTex = [sparseHeap newTextureWithDescriptor:std];
    assert(sparseTex && sparseTex.isSparse);

    // 5. Variable Rate Shading (MTLRasterizationRateMap) & Default Sample Positions
    float hRates[2] = {0.5f, 0.5f}, vRates[2] = {0.5f, 0.5f};
    MTLRasterizationRateLayerDescriptor *vrsLayer = [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:MTLSizeMake(2, 2, 0) horizontal:hRates vertical:vRates];
    MTLRasterizationRateMapDescriptor *vrsDesc = [MTLRasterizationRateMapDescriptor rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(1920, 1080, 0) layer:vrsLayer];
    RedNaviMTLRasterizationRateMap *vrs = [[RedNaviMTLRasterizationRateMap alloc] initWithDevice:nil descriptor:vrsDesc];
    assert(vrs && vrs.layerCount == 1 && vrs->coarseRate[0] == 2u && vrs->coarseRate[1] == 2u);
    MTLSize phys = [vrs physicalSizeForLayer:0];
    assert(phys.width == 960 && phys.height == 540);
    const size_t page = getpagesize();
    uint8_t *pages = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(pages != MAP_FAILED);
    memset(pages, 0x59, page * 2);
    RedNaviMTLBuffer *params = rn_test_inline_buffer(nil, pages, 2 * page, 0);
    assert(!mprotect(pages + page, page, PROT_READ));
    [vrs copyParameterDataToBuffer:(id)params offset:page - 16];
    for (unsigned i = 0; i < 48; i++) assert(pages[page - 16 + i] == 0x59);
    assert(!mprotect(pages + page, page, PROT_READ | PROT_WRITE));
    [vrs copyParameterDataToBuffer:(id)params offset:page - 16];
    assert(*(uint32_t *)(pages + page - 16) == 1920 && *(float *)(pages + page) == 960);
    assert(pages[page - 17] == 0x59 && pages[page + 32] == 0x59);
    [params markCallerMemoryGone];
    assert(!munmap(pages, page * 2));
    MTLCoordinate2D mapped = [vrs mapScreenToPhysicalCoordinates:MTLCoordinate2DMake(100.0f, 200.0f) forLayer:0];
    assert(fabsf(mapped.x - 50.0f) < 0.01f && fabsf(mapped.y - 100.0f) < 0.01f);
    MTLSamplePosition sp[4];
    rn_mtl_default_sample_positions(sp, 4);
    assert(sp[0].x > 0.0f && sp[0].x < 1.0f && sp[3].y > 0.0f && sp[3].y < 1.0f);

    // 6. Command Buffer Encoders for Ray Tracing & Sparse State
    RedNaviMTLCommandQueue *q = [[RedNaviMTLCommandQueue alloc] initWithDevice:nil];
    RedNaviMTLCommandBuffer *cb = (id)[q commandBuffer];
    RedNaviMTLBuffer *scratchBuf = [[RedNaviMTLBuffer alloc] initWithDevice:nil length:4096 options:MTLResourceStorageModeShared];
    id<MTLAccelerationStructureCommandEncoder> asEnc = [cb accelerationStructureCommandEncoder];
    [asEnc buildAccelerationStructure:blas descriptor:primDesc scratchBuffer:scratchBuf scratchBufferOffset:0];
    [asEnc endEncoding];
    id<MTLResourceStateCommandEncoder> rsEnc = [cb resourceStateCommandEncoder];
    [rsEnc updateTextureMapping:sparseTex mode:MTLSparseTextureMappingModeMap region:trOut mipLevel:0 slice:0];
    [rsEnc endEncoding];
    assert(cb->records.count == 2 && [cb->records[0] isKindOfClass:[RNAccelOp class]] && [cb->records[1] isKindOfClass:[RNSparseOp class]]);
    puts("Metal 3 full features (function tables, ray tracing, GPU ICB, sparse textures, VRS, sample positions): PASS");
}

static void test_native_driver_metal_gap_closures(void) {
    // 1. Purgeable state transitions + allocated byte accounting on Buffer, Texture, Heap
    size_t heapBytesBefore = atomic_load(&g_heap_bytes);
    RedNaviMTLBuffer *pbuf = [RedNaviMTLBuffer new];
    pbuf->len = 4096;
    pbuf->options = MTLResourceStorageModeShared;
    assert([pbuf setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateNonVolatile);
    assert([pbuf setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile);
    assert([pbuf setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateVolatile);
    assert([pbuf setPurgeableState:MTLPurgeableStateEmpty] == MTLPurgeableStateVolatile);
    assert([pbuf setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty);
    assert([pbuf setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateEmpty);

    RedNaviMTLTexture *ptex = rn_test_mip_texture(16, 16, 1, 1, MTLPixelFormatBGRA8Unorm, 1);
    assert(ptex != nil);
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (@available(macOS 26.0, *)) assert([ptex sparseTextureTier] == MTLTextureSparseTierNone);
#endif
    assert([ptex setPurgeableState:MTLPurgeableStateKeepCurrent] == MTLPurgeableStateNonVolatile);
    assert([ptex setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile);
    assert([ptex setPurgeableState:MTLPurgeableStateEmpty] == MTLPurgeableStateVolatile);
    assert([ptex setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty);

    MTLHeapDescriptor *phd = [MTLHeapDescriptor new];
    phd.type = MTLHeapTypeSparse;
    phd.size = 65536;
    phd.storageMode = MTLStorageModePrivate;
    RedNaviMTLHeap *pheap = [[RedNaviMTLHeap alloc] initWithDevice:nil descriptor:phd];
    assert(pheap != nil);
    assert(atomic_load(&g_heap_bytes) >= heapBytesBefore + 65536);
    assert([pheap setPurgeableState:MTLPurgeableStateVolatile] == MTLPurgeableStateNonVolatile);
    assert([pheap setPurgeableState:MTLPurgeableStateEmpty] == MTLPurgeableStateVolatile);
    assert(atomic_load(&g_heap_bytes) == heapBytesBefore);
    assert([pheap setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty);

    // Sparse texture reports isSparse (and MTLTextureSparseTier1 on macOS 26+)
    MTLHeapDescriptor *shd = [MTLHeapDescriptor new];
    shd.type = MTLHeapTypeSparse;
    shd.storageMode = MTLStorageModePrivate;
    shd.size = 1024 * 1024;
    RedNaviMTLHeap *sHeap = [[RedNaviMTLHeap alloc] initWithDevice:nil descriptor:shd];
    MTLTextureDescriptor *std = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:YES];
    std.storageMode = MTLStorageModePrivate;
    RedNaviMTLTexture *sTex = (RedNaviMTLTexture *)[sHeap newTextureWithDescriptor:std];
    assert(sTex != nil && sTex.isSparse);
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (@available(macOS 26.0, *)) assert([sTex sparseTextureTier] == MTLTextureSparseTier1);
#endif

    // 2. Managed resource didModifyRange: + synchronizeResource: / synchronizeTexture:slice:level:
    RedNaviMTLBuffer *mbuf = [RedNaviMTLBuffer new];
    mbuf->len = 1024;
    mbuf->options = MTLResourceStorageModeManaged;
    assert(mbuf != nil && !mbuf->hasDirtyRange_);
    [mbuf didModifyRange:NSMakeRange(64, 128)];
    assert(mbuf->hasDirtyRange_ && mbuf->dirtyLo_ == 64 && mbuf->dirtyHi_ == 192);
    [mbuf didModifyRange:NSMakeRange(128, 256)];
    assert(mbuf->dirtyLo_ == 64 && mbuf->dirtyHi_ == 384);
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:(id<MTLResource>)mbuf];
    [blit synchronizeTexture:(id<MTLTexture>)ptex slice:0 level:0];
    [blit endEncoding];
    assert(cb->records.count == 2);
    RNBlit *syncBufOp = cb->records[0];
    RNBlit *syncTexOp = cb->records[1];
    assert([syncBufOp isKindOfClass:[RNBlit class]] && syncBufOp->kind == 6 && syncBufOp->db == mbuf);
    assert([syncTexOp isKindOfClass:[RNBlit class]] && syncTexOp->kind == 6 && syncTexOp->dt == ptex);

    // 3. MTLLogState creation + validation (macOS 15+)
#if __has_include(<Metal/MTLLogState.h>)
    if (@available(macOS 15.0, *)) {
        Class devCls = objc_lookUpClass("RNHostTestDevice") ?: objc_allocateClassPair([NSObject class], "RNHostTestDevice", 0);
        if (!class_getInstanceMethod(devCls, @selector(newLogStateWithDescriptor:error:))) {
            if (!objc_lookUpClass("RNHostTestDevice")) objc_registerClassPair(devCls);
            rn_compute_install(devCls, [NSObject class]);
        }
        assert(class_getInstanceMethod(devCls, @selector(newLogStateWithDescriptor:error:)) != NULL);
        NSError *err = nil;
        assert(rn_create_log_state(nil, &err) == nil && err != nil && err.code == MTLLogStateErrorInvalid);
        MTLLogStateDescriptor *ld = [MTLLogStateDescriptor new];
        ld.level = MTLLogLevelInfo;
        ld.bufferSize = 512; // below 1024 minimum
        err = nil;
        assert(rn_create_log_state(ld, &err) == nil && err != nil && err.code == MTLLogStateErrorInvalidSize);
        ld.bufferSize = 4096;
        err = nil;
        id<MTLLogState> ls = rn_create_log_state(ld, &err);
        assert(ls != nil && err == nil && [ls isKindOfClass:[RedNaviMTLLogState class]]);
        [ls addLogHandler:^(NSString *sub, NSString *cat, MTLLogLevel lvl, NSString *msg) {
            (void)sub; (void)cat; (void)lvl; (void)msg;
        }];
        assert(((RedNaviMTLLogState *)ls)->handlers_.count == 1);
    }
#endif

    // 4. Piecewise non-uniform VRS coordinate round-trip (screen <-> physical)
    float hNonUniform[4] = {1.0f, 0.5f, 0.5f, 0.25f};
    float vNonUniform[2] = {1.0f, 0.5f};
    MTLRasterizationRateLayerDescriptor *nuLayer = [[MTLRasterizationRateLayerDescriptor alloc]
        initWithSampleCount:MTLSizeMake(4, 2, 0) horizontal:hNonUniform vertical:vNonUniform];
    MTLRasterizationRateMapDescriptor *nuDesc = [MTLRasterizationRateMapDescriptor
        rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(400, 200, 0) layer:nuLayer];
    RedNaviMTLRasterizationRateMap *nuMap = [[RedNaviMTLRasterizationRateMap alloc] initWithDevice:nil descriptor:nuDesc];
    assert(nuMap != nil);
    MTLSize nuPhys = [nuMap physicalSizeForLayer:0];
    // Horizontal: 100*1.0 + 100*0.5 + 100*0.5 + 100*0.25 = 225; Vertical: 100*1.0 + 100*0.5 = 150
    assert(nuPhys.width == 225 && nuPhys.height == 150);
    const float testXs[] = {0.0f, 50.0f, 100.0f, 150.0f, 250.0f, 360.0f, 400.0f};
    const float testYs[] = {0.0f, 25.0f, 100.0f, 160.0f, 200.0f};
    for (size_t i = 0; i < sizeof(testXs) / sizeof(testXs[0]); i++) {
        for (size_t j = 0; j < sizeof(testYs) / sizeof(testYs[0]); j++) {
            MTLCoordinate2D s = MTLCoordinate2DMake(testXs[i], testYs[j]);
            MTLCoordinate2D p = [nuMap mapScreenToPhysicalCoordinates:s forLayer:0];
            MTLCoordinate2D sBack = [nuMap mapPhysicalToScreenCoordinates:p forLayer:0];
            assert(fabsf(sBack.x - s.x) < 0.05f && fabsf(sBack.y - s.y) < 0.05f);
        }
    }

    // 5. MTLResidencySet accepts AccelerationStructure, VisibleFunctionTable, IntersectionFunctionTable
#if __has_include(<Metal/MTLResidencySet.h>)
    if (@available(macOS 15.0, *)) {
        id<MTLDevice> fakeDev = (id<MTLDevice>)[NSObject new];
        RedNaviMTLResidencySet *rset = [[RedNaviMTLResidencySet alloc] initWithDevice:fakeDev label:@"rt-res" capacity:8];
        RedNaviMTLAccelerationStructure *as = [[RedNaviMTLAccelerationStructure alloc] initWithDevice:fakeDev size:512 kind:0];
        RedNaviMTLVisibleFunctionTable *vft = [[RedNaviMTLVisibleFunctionTable alloc] initWithDevice:fakeDev functionCount:2];
        RedNaviMTLIntersectionFunctionTable *ift = [[RedNaviMTLIntersectionFunctionTable alloc] initWithDevice:fakeDev functionCount:2];
        [rset addAllocation:(id<MTLAllocation>)as];
        [rset addAllocation:(id<MTLAllocation>)vft];
        [rset addAllocation:(id<MTLAllocation>)ift];
        [rset commit];
        assert(rset.allocationCount == 3 && rset.allocatedSize >= 512);
    }
#endif

    // 6. IntersectionFunctionTable extended backing buffer & setBuffer:offset:atIndex:
    RedNaviMTLIntersectionFunctionTable *iftBuf = [[RedNaviMTLIntersectionFunctionTable alloc] initWithDevice:nil functionCount:3];
    assert(iftBuf != nil);
    assert(iftBuf.allocatedSize == (2u + 3u + RN_MTL_MAX_BUFFERS * 2u) * sizeof(uint32_t));
    [iftBuf setBuffer:(id<MTLBuffer>)mbuf offset:128 atIndex:2];
    assert(iftBuf->attachedBufs[2] == mbuf && iftBuf->attachedOffs[2] == 128);

    // 7. Honest supportsPrimitiveMotionBlur refusal
    rn_caps_provenance mbProv = RN_CAPS_PROBE;
    assert(rn_caps_answer("supportsPrimitiveMotionBlur", &mbProv) == 0 && mbProv == RN_CAPS_REFUSAL);

    // 8. Sandbox-safe IOSurface-backed cross-process shared event import
    NSDictionary *evProps = @{
        (id)kIOSurfaceWidth : @1024,
        (id)kIOSurfaceHeight : @1,
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @4096,
        (id)kIOSurfaceAllocSize : @4096,
        (id)kIOSurfacePixelFormat : @(0x42475241u),
    };
    IOSurfaceRef evSurf = IOSurfaceCreate((__bridge CFDictionaryRef)evProps);
    assert(evSurf != NULL);
    assert(IOSurfaceLock(evSurf, 0, NULL) == kIOReturnSuccess);
    RNEventState *evState = (RNEventState *)IOSurfaceGetBaseAddress(evSurf);
    memset(evState, 0, 4096);
    atomic_store(&evState->value, 42ull);
    IOSurfaceUnlock(evSurf, 0, NULL);
    NSString *ioName = [NSString stringWithFormat:@"iosurf:%u", IOSurfaceGetID(evSurf)];
    RedNaviMTLSharedEvent *ioEv = [[RedNaviMTLSharedEvent alloc] initWithDevice:nil shmName:ioName create:NO];
    assert(ioEv != nil && ioEv.signaledValue == 42ull);
    ioEv.signaledValue = 99ull;
    assert(ioEv.signaledValue == 99ull);
    ioEv = nil;
    CFRelease(evSurf);

    // 9. Metal 4 commit feedback + drawable sync methods
#if __has_include(<Metal/MTL4CommandQueue.h>)
    if (@available(macOS 26.0, *)) {
        RNMetal4CommitFeedback *fb = [[RNMetal4CommitFeedback alloc] initWithError:nil startTime:1.0 endTime:2.5];
        assert(fb != nil && fb.error == nil && fb.GPUStartTime == 1.0 && fb.GPUEndTime == 2.5);
    }
#endif

    // Clean up purgeable refs so byte counters return cleanly
    pbuf = nil;
    pheap = nil;
    sHeap = nil;
    puts("Native driver Metal gap closures (purgeable, didModifyRange/sync, LogState, piecewise VRS, residency, IFT, motion-blur cap, IOSurface SharedEvent): PASS");
}

static void test_async_compute_frame_reservation(void) {
    // 1. Standalone texture-bearing compute dispatch qualifies for async overlap
    //    and reserves sampled (read) and storage (write) textures while keeping
    //    buffersOnlyCompute = NO.
    RedNaviMTLTexture *srcTex = [RedNaviMTLTexture new];
    RedNaviMTLTexture *dstTex = [RedNaviMTLTexture new];
    RedNaviMTLTexture *otherTex = [RedNaviMTLTexture new];
    srcTex->img = (rn_vk_image *)(uintptr_t)0x10;
    dstTex->img = (rn_vk_image *)(uintptr_t)0x20;
    otherTex->img = (rn_vk_image *)(uintptr_t)0x30;
    srcTex->w = dstTex->w = otherTex->w = 64;
    srcTex->h = dstTex->h = otherTex->h = 64;
    srcTex->d = dstTex->d = otherTex->d = 1;
    srcTex->levels = dstTex->levels = otherTex->levels = 1;
    srcTex->alen = dstTex->alen = otherTex->alen = 1;
    srcTex->ttype = dstTex->ttype = otherTex->ttype = MTLTextureType2D;

    RedNaviMTLComputePipelineState *texPso = [RedNaviMTLComputePipelineState new];
    texPso->c = (rn_vk_compute *)(uintptr_t)0x100;
    texPso->nbind = 2;
    texPso->kind[0] = RN_VK_SAMPLED_IMAGE; texPso->metalIndex[0] = 0; texPso->count[0] = 1;
    texPso->kind[1] = RN_VK_STORAGE_IMAGE; texPso->metalIndex[1] = 1; texPso->count[1] = 1;

    RNDispatch *dp1 = [RNDispatch new];
    dp1->pso = texPso;
    dp1->texs[0] = srcTex;
    dp1->texs[1] = dstTex;
    dp1->groups = MTLSizeMake(4, 4, 1);
    dp1->tpt = MTLSizeMake(16, 16, 1);

    RNFrameResources *fTex = rn_frame_resources(@[dp1]);
    assert(fTex && fTex->hasCompute && !fTex->buffersOnlyCompute && !fTex->hasRenderPass);
    assert([fTex->reads containsObject:srcTex] && [fTex->writes containsObject:dstTex]);

    // Disjoint texture compute frame can overlap; conflicting read-after-write cannot.
    RNDispatch *dpDisjoint = [RNDispatch new];
    dpDisjoint->pso = texPso;
    dpDisjoint->texs[0] = srcTex;
    dpDisjoint->texs[1] = otherTex;
    dpDisjoint->groups = MTLSizeMake(4, 4, 1);
    dpDisjoint->tpt = MTLSizeMake(16, 16, 1);
    RNFrameResources *fDisjoint = rn_frame_resources(@[dpDisjoint]);
    assert(fDisjoint);
    rn_frame_enter(fTex);
    assert(rn_frame_available(fDisjoint));
    RNDispatch *dpConflict = [RNDispatch new];
    dpConflict->pso = texPso;
    dpConflict->texs[0] = dstTex;
    dpConflict->texs[1] = otherTex;
    dpConflict->groups = MTLSizeMake(4, 4, 1);
    dpConflict->tpt = MTLSizeMake(16, 16, 1);
    RNFrameResources *fConflict = rn_frame_resources(@[dpConflict]);
    assert(fConflict && !rn_frame_available(fConflict));
    rn_frame_leave(fTex);

    // 2. Combined RNRenderPass + RNDispatch qualifies for async overlap and enforces combined batch limit.
    RNRenderPass *rp = [RNRenderPass new];
    rp->nt = 1; rp->tex[0] = srcTex; rp->clear[0] = YES; rp->store[0] = YES;
    RNFrameResources *fMixed = rn_frame_resources(@[rp, dp1]);
    assert(fMixed && fMixed->hasRenderPass && fMixed->hasCompute && !fMixed->buffersOnlyCompute);
    NSMutableArray *tooMany = [NSMutableArray array];
    for (unsigned i = 0; i < RN_VK_RENDER_BATCH_LIMIT; i++) [tooMany addObject:rp];
    [tooMany addObject:dp1];
    assert(!rn_frame_resources(tooMany));

    // 3. Invalid compute dispatch (missing storage texture or misaligned storage offset) falls back to sync.
    RNDispatch *dpMissing = [RNDispatch new];
    dpMissing->pso = texPso;
    dpMissing->texs[0] = srcTex;
    dpMissing->groups = MTLSizeMake(4, 4, 1);
    dpMissing->tpt = MTLSizeMake(16, 16, 1);
    assert(!rn_frame_resources(@[dpMissing]));

    RedNaviMTLComputePipelineState *bufPso = [RedNaviMTLComputePipelineState new];
    bufPso->c = (rn_vk_compute *)(uintptr_t)0x200;
    bufPso->nbind = 1;
    bufPso->kind[0] = RN_VK_BUFFER; bufPso->metalIndex[0] = 0; bufPso->count[0] = 1;
    RedNaviMTLBuffer *cbuf = [RedNaviMTLBuffer new];
    cbuf->b = (rn_vk_buffer *)(uintptr_t)0x30; cbuf->len = 4096;
    RNDispatch *dpMisaligned = [RNDispatch new];
    dpMisaligned->pso = bufPso;
    dpMisaligned->bufs[0] = cbuf;
    dpMisaligned->offs[0] = 2;
    dpMisaligned->groups = MTLSizeMake(1, 1, 1);
    dpMisaligned->tpt = MTLSizeMake(1, 1, 1);
    assert(!rn_frame_resources(@[dpMisaligned]));

    // 4. Buffer-only compute dispatch preserves buffersOnlyCompute = YES.
    RNDispatch *dpBufOk = [RNDispatch new];
    dpBufOk->pso = bufPso;
    dpBufOk->bufs[0] = cbuf;
    dpBufOk->offs[0] = 0;
    dpBufOk->groups = MTLSizeMake(1, 1, 1);
    dpBufOk->tpt = MTLSizeMake(1, 1, 1);
    RNFrameResources *fBuf = rn_frame_resources(@[dpBufOk]);
    assert(fBuf && fBuf->hasCompute && fBuf->buffersOnlyCompute);

    srcTex->img = dstTex->img = otherTex->img = NULL;
    texPso->c = bufPso->c = NULL;
    cbuf->b = NULL;
}

static void test_merged_mtl3_bugfix_regressions(void) {
    // 1. Uncommitted RedNaviMTLIOBuffer must balance dispatch_group_enter on dealloc without crashing.
#if __has_include(<Metal/MTLIOCommandQueue.h>)
    if (@available(macOS 13.0, *)) {
        @autoreleasepool {
            RedNaviMTLIOBuffer *uncommitted = [[RedNaviMTLIOBuffer alloc] initWithQueue:nil retained:YES];
            assert(uncommitted != nil);
            uncommitted = nil;
        }
    }
#endif
    // 2. RedNaviMTLArchitecture copyWithZone: must return +1 retained object under ARC.
    if (@available(macOS 14.0, *)) {
        @autoreleasepool {
            id arch = rn_mtl3_architecture();
            if (arch) {
                id copy1 = [arch copy];
                id copy2 = [arch copy];
                assert(copy1 == arch && copy2 == arch);
                copy1 = nil;
                copy2 = nil;
                assert([[arch name] isKindOfClass:[NSString class]]);
            }
        }
    }
    // 3. Render encoder default tessFactorScale is 1.0f, explicit 0.0f is preserved, tileWidth/tileHeight == 16,
    //    and recycled RNDraw entries reset requiresIndirectFirstInstance to NO.
    {
        RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:nil executionQueue:nil handlers:nil];
        RNRenderPass *pass1 = [RNRenderPass new];
        RedNaviMTLRenderCommandEncoder *enc1 = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:pass1];
        assert([enc1 tileWidth] == 16 && [enc1 tileHeight] == 16);
        assert(enc1->tessFactorScale == 1.0f);
        RedNaviMTLRenderPipelineState *dummyPso = [RedNaviMTLRenderPipelineState new];
        enc1->pso = dummyPso;
        [enc1 drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        assert(pass1->drawCount == 1 && pass1->draws[0].tessFactorScale == 1.0f);
        [enc1 setTessellationFactorScale:0.0f];
        [enc1 drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        assert(pass1->drawCount == 2 && pass1->draws[1].tessFactorScale == 0.0f);
        RedNaviMTLBuffer *patches = [RedNaviMTLBuffer new], *controls = [RedNaviMTLBuffer new];
        RedNaviMTLBuffer *args = [RedNaviMTLBuffer new];
        [enc1 setTessellationFactorBuffer:(id)patches offset:8 instanceStride:16];
        [enc1 drawIndexedPatches:40 patchStart:2 patchCount:4 patchIndexBuffer:(id)patches patchIndexBufferOffset:32
            controlPointIndexBuffer:(id)controls controlPointIndexBufferOffset:64 instanceCount:5 baseInstance:6];
        [enc1 drawPatches:3 patchIndexBuffer:(id)patches patchIndexBufferOffset:16 indirectBuffer:(id)args indirectBufferOffset:48];
        [enc1 drawIndexedPatches:4 patchIndexBuffer:nil patchIndexBufferOffset:0 controlPointIndexBuffer:(id)controls
            controlPointIndexBufferOffset:8 indirectBuffer:(id)args indirectBufferOffset:24];
        assert(pass1->drawCount == 5);
        const RNDraw *patch = &pass1->draws[2], *indirect = patch + 1, *indexed = indirect + 1;
        assert(patch->isTess && patch->patchControlPoints == 32 && patch->vertexStart == 2 && patch->vertexCount == 4);
        assert(patch->patchIndexBound && patch->patchIndexOff == 32 && patch->ctrlPtIndexOff == 64);
        assert(patch->instanceCount == 5 && patch->baseInstance == 6 && !patch->indirect);
        assert(indirect->indirect == args && indirect->indirectOffset == 48 && !indirect->ctrlPtIndexBuf);
        assert(indirect->tessFactorBuf == patches && indirect->tessFactorOff == 8 && indirect->tessFactorStride == 16);
        assert(!indexed->patchIndexBound && indexed->ctrlPtIndexBuf == controls && indexed->ctrlPtIndexOff == 8);
        assert(indexed->indirect == args && indexed->indirectOffset == 24);
        pass1->draws[0].requiresIndirectFirstInstance = YES;
        pass1 = nil; // returns draw array to g_drawPool

        RNRenderPass *pass2 = [RNRenderPass new];
        RedNaviMTLRenderCommandEncoder *enc2 = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:pass2];
        enc2->pso = dummyPso;
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        assert(pass2->drawCount == 1 && pass2->draws[0].requiresIndirectFirstInstance == NO);
    }
    // 4. Local fallback argument encoder sorts MTLArgumentDescriptors by ascending index.
    {
        MTLArgumentDescriptor *d2 = [MTLArgumentDescriptor argumentDescriptor];
        d2.index = 2;
        d2.dataType = MTLDataTypeUInt;
        MTLArgumentDescriptor *d0 = [MTLArgumentDescriptor argumentDescriptor];
        d0.index = 0;
        d0.dataType = MTLDataTypeUInt2;
        id<MTLArgumentEncoder> enc = rn_descriptor_argument_encoder(nil, @[d2, d0]);
        assert(enc != nil);
        RedNaviMTLArgumentEncoder *re = (RedNaviMTLArgumentEncoder *)enc;
        const rn_air_arg_entry *e0 = [re findEntryAtIndex:0 elementOffset:NULL];
        const rn_air_arg_entry *e2 = [re findEntryAtIndex:2 elementOffset:NULL];
        assert(e0 && e2 && e0->offset == 0 && e2->offset == 8);
    }
    // 5. 3-arg writeCompactedAccelerationStructureSize:toBuffer:offset: defaults to 64-bit MTLDataTypeULong.
    if (@available(macOS 11.0, *)) {
        RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:nil executionQueue:nil handlers:nil];
        RedNaviMTLAccelerationStructureCommandEncoder *ace =
            [[RedNaviMTLAccelerationStructureCommandEncoder alloc] initWithCommandBuffer:cb];
        RedNaviMTLAccelerationStructure *as = [RedNaviMTLAccelerationStructure new];
        RedNaviMTLBuffer *buf = [RedNaviMTLBuffer new];
        [ace writeCompactedAccelerationStructureSize:(id)as toBuffer:(id)buf offset:0];
        assert(cb->records.count == 1);
        RNAccelOp *op = cb->records[0];
        assert(op->kind == RN_ACCEL_OP_WRITE_COMPACTED_SIZE && op->size32 == NO);
    }
}

static void test_vm_cache_and_render_area_descriptor(void) {
    // 1. rn_range_live() caches verified VM regions, respects RO vs RW, and invalidates cleanly.
    const size_t page = getpagesize();
    void *mem = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(mem != MAP_FAILED);
    rn_range_cache_invalidate(mem, page);
    assert(rn_range_live(mem, page, true));
    assert(rn_vm_region_cache_lookup(&g_vm_region_cache, (uintptr_t)mem, page, 1,
        rn_profile_now(), RN_VM_REGION_CACHE_TTL_NS) == rn_vm_region_cache_enabled());
    rn_range_cache_invalidate(mem, page);
    assert(rn_vm_region_cache_lookup(&g_vm_region_cache, (uintptr_t)mem, page, 1,
        rn_profile_now(), RN_VM_REGION_CACHE_TTL_NS) == 0);
    assert(mprotect(mem, page, PROT_READ) == 0);
    assert(rn_range_live(mem, page, false));
    assert(!rn_range_live(mem, page, true));
    assert(rn_vm_region_cache_lookup(&g_vm_region_cache, (uintptr_t)mem, page, 1,
        rn_profile_now(), RN_VM_REGION_CACHE_TTL_NS) == 0);
    assert(munmap(mem, page) == 0);
    assert(!rn_range_live(mem, page, false));

    // 2. MTLRenderPassDescriptor.renderTargetWidth/Height clamps RNRenderPass.areaW/areaH only when smaller.
    RedNaviMTLTexture *color = [RedNaviMTLTexture new];
    color->w = 64; color->h = 48; color->d = 1; color->levels = 1; color->alen = 1;
    color->samples = 1; color->texel = 4; color->blockDim = 1; color->pf = MTLPixelFormatBGRA8Unorm;
    color->usage_ = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    MTLRenderPassDescriptor *rpdDefault = [MTLRenderPassDescriptor renderPassDescriptor];
    rpdDefault.colorAttachments[0].texture = (id<MTLTexture>)color;
    rpdDefault.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpdDefault.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc0 = [cb renderCommandEncoderWithDescriptor:rpdDefault];
    assert(enc0 != nil);
    [enc0 endEncoding];
    RNRenderPass *rp0 = cb->records.lastObject;
    assert(rp0 && rp0->areaW == 0 && rp0->areaH == 0);

    MTLRenderPassDescriptor *rpdSmall = [MTLRenderPassDescriptor renderPassDescriptor];
    rpdSmall.colorAttachments[0].texture = (id<MTLTexture>)color;
    rpdSmall.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpdSmall.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpdSmall.renderTargetWidth = 20;
    rpdSmall.renderTargetHeight = 30;
    id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rpdSmall];
    assert(enc1 != nil);
    [enc1 endEncoding];
    RNRenderPass *rp1 = cb->records.lastObject;
    assert(rp1 && rp1->areaW == 20 && rp1->areaH == 30);

    MTLRenderPassDescriptor *rpdWidthOnly = [MTLRenderPassDescriptor renderPassDescriptor];
    rpdWidthOnly.colorAttachments[0].texture = (id<MTLTexture>)color;
    rpdWidthOnly.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpdWidthOnly.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpdWidthOnly.renderTargetWidth = 20;
    rpdWidthOnly.renderTargetHeight = 48;
    id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rpdWidthOnly];
    assert(enc2 != nil);
    [enc2 endEncoding];
    RNRenderPass *rp2 = cb->records.lastObject;
    assert(rp2 && rp2->areaW == 20 && rp2->areaH == 0);
}

static void test_draw_stage_and_resource_generations(void) {
    RedNaviMTLTexture *color = [RedNaviMTLTexture new];
    color->w = 64; color->h = 64; color->d = 1; color->levels = 1; color->alen = 1;
    color->samples = 1; color->texel = 4; color->blockDim = 1; color->pf = MTLPixelFormatBGRA8Unorm;
    color->storageMode_ = MTLStorageModePrivate;
    color->usage_ = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

    RedNaviMTLTexture *texA = [RedNaviMTLTexture new];
    texA->w = 16; texA->h = 16; texA->d = 1; texA->levels = 1; texA->alen = 1;
    texA->samples = 1; texA->texel = 4; texA->blockDim = 1; texA->pf = MTLPixelFormatRGBA8Unorm;
    texA->storageMode_ = MTLStorageModePrivate;

    RedNaviMTLTexture *texB = [RedNaviMTLTexture new];
    texB->w = 16; texB->h = 16; texB->d = 1; texB->levels = 1; texB->alen = 1;
    texB->samples = 1; texB->texel = 4; texB->blockDim = 1; texB->pf = MTLPixelFormatRGBA8Unorm;
    texB->storageMode_ = MTLStorageModePrivate;

    RedNaviMTLBuffer *bufA = [RedNaviMTLBuffer new];
    bufA->len = 4096;
    RedNaviMTLBuffer *bufB = [RedNaviMTLBuffer new];
    bufB->len = 4096;

    RedNaviMTLRenderPipelineState *psoA = [RedNaviMTLRenderPipelineState new];
    RedNaviMTLRenderPipelineState *psoB = [RedNaviMTLRenderPipelineState new];

    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = (id<MTLTexture>)color;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
    assert(enc != nil);

    uint32_t v0[4] = {1, 2, 3, 4}, v1[4] = {5, 6, 7, 8}, f0[4] = {9, 10, 11, 12};
    [enc setRenderPipelineState:(id<MTLRenderPipelineState>)psoA];
    [enc setVertexBuffer:(id<MTLBuffer>)bufA offset:0 atIndex:1];
    [enc setFragmentTexture:(id<MTLTexture>)texA atIndex:0];
    [enc setVertexBytes:v0 length:sizeof(v0) atIndex:0];
    [enc setFragmentBytes:f0 length:sizeof(f0) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    // Identical fragment bytes + changing vertex bytes + vertex buffer offset change:
    // stageBindGen[0] advances, stageBindGen[1] and resourceGen stay unchanged.
    [enc setVertexBytes:v1 length:sizeof(v1) atIndex:0];
    [enc setFragmentBytes:f0 length:sizeof(f0) atIndex:0];
    [enc setVertexBufferOffset:256 atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    // Changing fragment texture advances stageBindGen[1] and resourceGen.
    [enc setFragmentTexture:(id<MTLTexture>)texB atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

    // Changing vertex buffer + pipeline advances resourceGen and invalidates singlePsoValid.
    [enc setVertexBuffer:(id<MTLBuffer>)bufB offset:0 atIndex:1];
    [enc setRenderPipelineState:(id<MTLRenderPipelineState>)psoB];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];

    RNRenderPass *rp = cb->records.lastObject;
    assert(rp && rp->drawCount == 4);
    assert(!rp->singlePsoValid);
    assert(rp->draws[0].stageBindGen[0] != 0 && rp->draws[0].stageBindGen[1] != 0 && rp->draws[0].resourceGen != 0);
    assert(rp->draws[1].stageBindGen[0] != rp->draws[0].stageBindGen[0]);
    assert(rp->draws[1].stageBindGen[1] == rp->draws[0].stageBindGen[1]);
    assert(rp->draws[1].resourceGen == rp->draws[0].resourceGen);
    assert(rp->draws[2].stageBindGen[1] != rp->draws[1].stageBindGen[1]);
    assert(rp->draws[2].resourceGen != rp->draws[1].resourceGen);
    assert(rp->draws[3].stageBindGen[0] != rp->draws[2].stageBindGen[0]);
    assert(rp->draws[3].resourceGen != rp->draws[2].resourceGen);

    RNFrameResources *frame = rn_frame_resources(cb->records);
    assert(frame != nil);
    assert([frame->writes containsObject:color]);
    assert([frame->reads containsObject:bufA] && [frame->reads containsObject:bufB]);
    assert([frame->reads containsObject:texA] && [frame->reads containsObject:texB]);

    // Single-PSO pass must preserve singlePsoValid == YES and singlePso == psoA.
    RedNaviMTLCommandBuffer *cb2 = rn_test_command_buffer();
    id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rpd];
    [enc2 setRenderPipelineState:(id<MTLRenderPipelineState>)psoA];
    [enc2 setVertexBytes:v0 length:sizeof(v0) atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc2 setVertexBytes:v1 length:sizeof(v1) atIndex:0];
    [enc2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc2 endEncoding];
    RNRenderPass *rpSingle = cb2->records.lastObject;
    assert(rpSingle && rpSingle->drawCount == 2 && rpSingle->singlePsoValid && rpSingle->singlePso == psoA);
}

static void test_phase1_icb_tile_and_mtl4_regressions(void) {
    // 1. CPU-only ICB hits _cachedSnapshot via _activeBits even when _gpuRecordBuf exists,
    //    and drops back to fresh GPU-slot scan once gpuResourceID is exposed.
    {
        MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = MTLIndirectCommandTypeDraw;
        desc.inheritPipelineState = YES;
        desc.inheritBuffers = YES;
        RedNaviMTLIndirectCommandBuffer *icb =
            [[RedNaviMTLIndirectCommandBuffer alloc] initWithDevice:nil descriptor:desc size:256 options:MTLResourceStorageModeShared];
        assert(icb != nil);
        // Simulate a GPU-backed ICB buffer even in pure host mode without a Vulkan ICD.
        icb->_gpuRecordBuf = [RedNaviMTLBuffer new];
        id<MTLIndirectRenderCommand> cmd = [icb indirectRenderCommandAtIndex:130];
        [cmd drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        RNICBSnapshot *s1 = [icb activeSnapshot:NSMakeRange(0, 256)];
        RNICBSnapshot *s2 = [icb activeSnapshot:NSMakeRange(0, 256)];
        assert(s1 == s2 && s1->activeCommands.count == 1 && s1->activeCommands[0]->state.count == 3);
        (void)[icb gpuResourceID];
        assert(icb->_gpuAddressExposed == YES);
        RNICBSnapshot *s3 = [icb activeSnapshot:NSMakeRange(0, 256)];
        assert(s3 != s1 && s3->activeCommands.count == 1);
        icb->_gpuRecordBuf = nil;
    }
    // Sparse indirect expansion preserves bindings and applies the incoming
    // barrier only to the first command. No GPU buffers are required here.
    {
        RNRenderPass *pass = [RNRenderPass new];
        RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
        RedNaviMTLRenderCommandEncoder *enc = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:pass];
        RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
        p->indirectCommands = YES;
        [enc setRenderPipelineState:(id)p];
        RedNaviMTLTexture *tex = [RedNaviMTLTexture new];
        [enc setFragmentTexture:(id)tex atIndex:127];
        unsigned word = 123;
        [enc setVertexBytes:&word length:sizeof(word) atIndex:3];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:12 vertexCount:3];
        MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = MTLIndirectCommandTypeDraw;
        desc.inheritPipelineState = desc.inheritBuffers = YES;
        RNICBExecution *work = [RNICBExecution new];
        work->buffer = [[RedNaviMTLIndirectCommandBuffer alloc] initWithDevice:nil descriptor:desc size:2 options:0];
        work->range = NSMakeRange(0, 2);
        for (unsigned i = 0; i < 2; i++)
            [[work->buffer indirectRenderCommandAtIndex:i] drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:i vertexCount:3 instanceCount:1 baseInstance:0];
        enc->barrierBeforeDraw = YES;
        [enc recordIndirectExecution:work];
        assert(!rn_icb_expand_pass(pass) && pass->drawCount == 3 && !pass->hasICBDraws);
        for (unsigned i = 0; i < 3; i++) {
            RNDraw *d = &pass->draws[i];
            assert(!d->icb && d->vertexStart == (i ? i - 1 : 12) && d->barrierBefore == (i == 1));
            assert(d->texs[1][127] == tex && d->bytesLen[0][3] == sizeof(word));
            assert(!memcmp(d->bytesPtr[0][3], &word, sizeof(word)));
        }
    }
    // Tile splits must empty both tiers of the pointer index, including the last hit.
    {
        RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();
        RNRenderPass *pass = [RNRenderPass new];
        RedNaviMTLRenderCommandEncoder *enc = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:pass];
        RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
        p->isTile = YES;
        [enc setRenderPipelineState:(id)p];
        pass->clearDepth = YES;
        for (unsigned i = 0; i < 100; i++) rn_pass_retain(pass, [NSObject new]);
        NSMutableArray *owned = [NSMutableArray array];
        for (unsigned i = 0; i < pass->retainedInlineCount; i++)
            [owned addObject:(__bridge id)pass->retainedInline[i]];
        if (pass->retained) [owned addObjectsFromArray:pass->retained];
        assert(pass->seenOverflow && owned.count == 101);
        [enc dispatchThreadsPerTile:MTLSizeMake(1, 1, 1)];
        assert(!pass->seenOverflow && !pass->seenCount && !pass->lastRetained && !pass->retained && !pass->retainedInlineCount);
        for (id obj in owned.reverseObjectEnumerator) rn_pass_retain(pass, obj);
        assert(pass->retainedInlineCount + pass->retained.count == owned.count);
    }
    // Tile stage 128-texture mask supports slots >= 64 without truncation/UB.
    {
        RedNaviMTLCommandBuffer *cb = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:nil executionQueue:nil handlers:nil];
        RNRenderPass *pass = [RNRenderPass new];
        RedNaviMTLRenderCommandEncoder *enc = [[RedNaviMTLRenderCommandEncoder alloc] initWithCommandBuffer:cb pass:pass];
        RedNaviMTLTexture *hiTex = [RedNaviMTLTexture new];
        [enc setTileTexture:(id)hiTex atIndex:127];
        assert(enc->tileState != nil);
        assert((enc->tileState->texMask & RN_TM_BIT(127)) != 0);
        RNTileStageState *copy = [enc->tileState snapshotCopy];
        assert(copy->texs[127] == hiTex && (copy->texMask & RN_TM_BIT(127)) != 0);
        RNTileDispatch *td = [RNTileDispatch new];
        td->state = copy;
        __block unsigned seenHi = 0;
        rn_tile_scan_textures(td, ^(RedNaviMTLTexture *t, BOOL rd, BOOL wr) {
            (void)rd; (void)wr;
            if (t == hiTex) seenHi++;
        });
        assert(seenHi == 1);
    }
}

static void test_audit_metal_regressions(void) {
    // 1. noCopyBuffersUsedFrom: includes rp->timestamps, stored linear RT, and bl->st linear backing;
    //    callerBackedOnly:YES skips all non-callerBacked buffers (returning nil when none exist).
    RedNaviMTLBuffer *tsBuf = [RedNaviMTLBuffer new];
    RedNaviMTLBuffer *rtLinearBuf = [RedNaviMTLBuffer new];
    RedNaviMTLBuffer *blitSrcBuf = [RedNaviMTLBuffer new];
    RedNaviMTLBuffer *blitDstTexelBuf = [RedNaviMTLBuffer new];
    RedNaviMTLCommandBuffer *cb = rn_test_command_buffer();

    RNRenderPass *pass = [RNRenderPass new];
    pass->nt = 1;
    pass->store[0] = YES;
    RedNaviMTLTexture *rtTex = [RedNaviMTLTexture new];
    rtTex->srcBuf = rtLinearBuf;
    pass->tex[0] = rtTex;
    RNRenderTimestamp *ts = [RNRenderTimestamp new];
    ts->buffer = tsBuf;
    pass->timestamps = [NSMutableArray arrayWithObject:ts];
    [cb->records addObject:pass];

    RNBlit *blit = [RNBlit new];
    RedNaviMTLTexture *srcLin = [RedNaviMTLTexture new];
    srcLin->srcBuf = blitSrcBuf;
    blit->st = srcLin;
    blit->dt = rn_test_texel_texture(blitDstTexelBuf);
    [cb->records addObject:blit];

    NSSet *allUsed = [cb noCopyBuffersUsedFrom:0];
    assert([allUsed containsObject:tsBuf]);
    assert([allUsed containsObject:rtLinearBuf]);
    assert([allUsed containsObject:blitSrcBuf]);
    assert([allUsed containsObject:blitDstTexelBuf]);
    assert([cb noCopyBuffersUsedFrom:0 callerBackedOnly:YES] == nil);

    tsBuf->callerBacked = YES;
    NSSet *onlyCaller = [cb noCopyBuffersUsedFrom:0 callerBackedOnly:YES];
    assert(onlyCaller.count == 1 && [onlyCaller containsObject:tsBuf]);
    tsBuf->callerBacked = NO;

    // 2. Concurrent markCallerMemoryGone is race-free, never calls userDealloc, and clears userPtr atomically.
    __block atomic_int deallocCalled = 0;
    uint8_t fakeMem[64] = {0};
    RedNaviMTLBuffer *raceBuf = [RedNaviMTLBuffer new];
    raceBuf->userPtr = fakeMem;
    raceBuf->len = sizeof(fakeMem);
    raceBuf->userDealloc = ^(void *p, NSUInteger l) { (void)p; (void)l; atomic_fetch_add(&deallocCalled, 1); };
    dispatch_apply(8, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
        (void)i;
        [raceBuf markCallerMemoryGone];
    });
    assert(rn_buf_user_gone(raceBuf) && rn_buf_user_ptr(raceBuf) == NULL && atomic_load(&deallocCalled) == 0);

    // 3. rn_scatter_no_copy safely ignores revoked/null buffers without dereferencing NULL.
    RNNoCopySpan spans[128];
    for (size_t i = 0; i < 128; i++) spans[i] = (RNNoCopySpan){.buffer = raceBuf, .lo = i * 4, .hi = i * 4 + 4};
    BOOL handled = NO;
    assert(rn_scatter_no_copy(spans, 128, &handled) == YES && handled == NO);

    // 4. linearGpuWritten prevents rn_blit_linear_region(..., write=NO) from overwriting GPU-rendered stage bytes.
    uint8_t srcBytes[16], stageBytes[16];
    memset(srcBytes, 0xAA, sizeof(srcBytes));
    memset(stageBytes, 0x55, sizeof(stageBytes));
    RedNaviMTLBuffer *linBuf = [RedNaviMTLBuffer new];
    linBuf->len = sizeof(srcBytes);
    RedNaviMTLTexture *linTex = [RedNaviMTLTexture new];
    linTex->srcBuf = linBuf;
    linTex->w = 2; linTex->h = 2; linTex->texel = 4; linTex->srcBpr = 8;
    linTex->linearGpuWritten = YES;
    assert(rn_blit_linear_region(linTex, stageBytes, MTLOriginMake(0, 0, 0), MTLSizeMake(2, 2, 1), NO) == YES);
    for (size_t i = 0; i < sizeof(stageBytes); i++) assert(stageBytes[i] == 0x55);

    // 5. bindBuffer no-op early-out preserves stageBindGen and resourceGen.
    RedNaviMTLRenderCommandEncoder *enc = [RedNaviMTLRenderCommandEncoder new];
    enc->pass = [RNRenderPass new];
    enc->resourceGen = 1;
    enc->stageBindGen[0] = 1;
    RedNaviMTLBuffer *vb = [RedNaviMTLBuffer new];
    [enc bindBuffer:(id<MTLBuffer>)vb offset:16 index:0 stage:0];
    const uint32_t rg1 = enc->resourceGen, sg1 = enc->stageBindGen[0];
    [enc bindBuffer:(id<MTLBuffer>)vb offset:16 index:0 stage:0];
    assert(enc->resourceGen == rg1 && enc->stageBindGen[0] == sg1);
    [enc bindBuffer:(id<MTLBuffer>)vb offset:32 index:0 stage:0];
    assert(enc->resourceGen == rg1 && enc->stageBindGen[0] == sg1 + 1);

    // 6. In-place PSO cache key hash prefix (vk != NULL) vs archive serialization (vk == NULL).
    RedNaviMTLFunction *fn1 = [RedNaviMTLFunction new];
    fn1->name = @"k_main"; fn1->bitcode = [@"BC_A" dataUsingEncoding:NSUTF8StringEncoding];
    RedNaviMTLFunction *fn2 = [RedNaviMTLFunction new];
    fn2->name = @"k_main"; fn2->bitcode = [@"BC_B" dataUsingEncoding:NSUTF8StringEncoding];
    rn_vk *fakeVk = (rn_vk *)(uintptr_t)0x1000;
    NSData *k1 = rn_compute_pso_cache_key(nil, fakeVk, fn1, @"lbl", 256, MTLSizeMake(0, 0, 0), NO, NO);
    NSData *k2 = rn_compute_pso_cache_key(nil, fakeVk, fn2, @"lbl", 256, MTLSizeMake(0, 0, 0), NO, NO);
    NSData *ka = rn_compute_pso_cache_key(nil, NULL, fn1, @"lbl", 256, MTLSizeMake(0, 0, 0), NO, NO);
    assert(k1.length == ka.length + sizeof(rn_surface_digest));
    assert(memcmp(k1.bytes, k2.bytes, sizeof(rn_surface_digest)) != 0);

    // 7. rn_caller_pages_live handles split anonymous regions without failing, and catches PROT_NONE.
    const size_t pg = vm_page_size;
    uint8_t *split = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(split != MAP_FAILED);
    assert(mprotect(split + pg, pg, PROT_READ) == 0); // splits into 3 anonymous VM regions (RW | RO | RW)
    assert(rn_caller_pages_live(split, 3 * pg, NO) == YES);
    assert(rn_caller_pages_live(split, 3 * pg, YES) == NO);
    assert(mprotect(split + pg, pg, PROT_NONE) == 0);
    assert(rn_caller_pages_live(split, 3 * pg, NO) == NO);
    munmap(split, 3 * pg);

    // 8. rn_prepare_frame sets allBlitsDeviceSafe=YES when a frame has no blits
    //    so same-queue overlap on Private render textures is preserved.
    {
        RedNaviMTLTexture *privTex = [RedNaviMTLTexture new];
        privTex->storageMode_ = MTLStorageModePrivate;
        RNRenderPass *rp = [RNRenderPass new];
        rp->nt = 1;
        rp->tex[0] = privTex;
        rp->store[0] = YES;
        id fakeQueue = [NSObject new];
        RedNaviMTLCommandBuffer *cb1 = [RedNaviMTLCommandBuffer new];
        cb1->records = [NSMutableArray arrayWithObject:rp];
        cb1->queue = fakeQueue;
        RNFrameResources *f1 = rn_prepare_frame(cb1);
        assert(f1 && !f1->hasBlit && f1->hasTexture && f1->allBlitsDeviceSafe);
        RNFrameResources *f2 = rn_prepare_frame(cb1);
        assert(f2 && f2->allBlitsDeviceSafe);
    }

    // 9. RNFrameResources uses inlineAccesses[8] without heap allocation for <=8
    //    accesses and grows cleanly to heap beyond 8 accesses.
    {
        RNFrameResources *fr = [[RNFrameResources alloc] initFast];
        NSMutableArray<RedNaviMTLBuffer *> *bufs = [NSMutableArray array];
        for (unsigned i = 0; i < 12; i++) {
            RedNaviMTLBuffer *b = [RedNaviMTLBuffer new];
            b->len = 256;
            b->implicitZeroDone = YES;
            [bufs addObject:b];
            assert(rn_reserve_buffer_range(fr, b, NO, 0, 64));
            if (i < 8) assert(fr->bufferAccesses == fr->inlineAccesses);
            else assert(fr->bufferAccesses != fr->inlineAccesses);
        }
        assert(fr->accessCount == 12);
        for (unsigned i = 0; i < 12; i++) {
            assert(fr->bufferAccesses[i].buffer == bufs[i] && fr->bufferAccesses[i].end == 64);
        }
    }

    // 10. rn_caller_buffer_span_live catches mach_vm_remap page replacement (same
    //     VM object, different offset) while allowing mprotect-split regions.
    {
        uint8_t *p = mmap(NULL, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        assert(p != MAP_FAILED);
        memset(p, 0x6a, 4 * pg);
        RedNaviMTLBuffer *nb = [RedNaviMTLBuffer new];
        nb->userPtr = p;
        nb->len = 3 * pg;
        [nb trackCallerStorage];
        assert(nb->userVmObj != 0);
        BOOL replaced = NO;
        assert(rn_caller_buffer_span_live(nb, pg, 16, YES, &replaced) == YES && !replaced);
        assert(mprotect(p + pg, pg, PROT_READ) == 0);
        assert(rn_caller_buffer_span_live(nb, 0, 3 * pg, NO, &replaced) == YES && !replaced);
        assert(rn_caller_buffer_span_live(nb, pg, 16, YES, &replaced) == NO && !replaced);
        assert(mprotect(p + pg, pg, PROT_READ | PROT_WRITE) == 0);
        mach_vm_address_t target = (uintptr_t)(p + pg);
        vm_prot_t cur, max;
        assert(mach_vm_remap(mach_task_self(), &target, pg, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
            mach_task_self(), (uintptr_t)(p + 3 * pg), FALSE, &cur, &max, VM_INHERIT_NONE) == KERN_SUCCESS);
        assert(rn_caller_buffer_span_live(nb, pg, 16, YES, &replaced) == NO && replaced == YES);
        assert(rn_caller_buffer_span_live(nb, 0, 3 * pg, NO, &replaced) == NO && replaced == YES);
        nb->userPtr = NULL;
        atomic_fetch_sub_explicit(&g_nocopy_active, 1, memory_order_release);
        munmap(p, 4 * pg);
    }
}

static void test_unaligned_compute_bounce_helpers(void) {
    assert(rn_offset_aligned(0, 4) && rn_offset_aligned(1184, 4));
    assert(!rn_offset_aligned(1182, 4) && !rn_offset_aligned(1182, 16));
    assert(rn_offset_aligned(1182, 2) && rn_offset_aligned(1182, 0));
    assert(rn_lcm_align(4, 16) == 16 && rn_lcm_align(4, 6) == 12 && rn_lcm_align(16, 16) == 16);
}

static int unaligned_compute_bounce_main(const char *dir) {
    if (!rn_test_swiftshader_dir(dir)) return 2;
    setenv("RN_METAL_COMPUTE", "1", 1);
    rn_vk *vk = rn_vk_shared();
    assert(vk);
    const uint64_t al = rn_vk_storage_offset_alignment(vk);
    assert(al >= 4);

    const size_t total = 2048;
    const uint64_t unalignedOff = 1182;
    assert(!rn_offset_aligned(unalignedOff, al));
    rn_vk_buffer *raw = rn_vk_buffer_create(vk, total);
    assert(raw);
    uint8_t *host = rn_vk_buffer_contents(raw);
    assert(host);
    for (size_t i = 0; i < total; i++) host[i] = (uint8_t)(i * 3 + 7);

    RedNaviMTLBuffer *mtlBuf = [RedNaviMTLBuffer new];
    mtlBuf->b = raw;
    mtlBuf->len = total;

    // 1. Default strict bind rejects unaligned offset (graphics contract stays strict).
    unsigned kind[2] = {RN_VK_BUFFER, RN_VK_BUFFER};
    unsigned mi[2] = {0, 1};
    unsigned cnt[2] = {1, 1};
    RNDispatch *d = [RNDispatch new];
    d->bufs[0] = mtlBuf;
    d->offs[0] = unalignedOff;
    d->bufMask = 1u;
    d->hasMasks = YES;
    rn_vk_arg av[RN_VK_MAX_BINDINGS];
    NSMutableArray<NSValue *> *temps = [NSMutableArray new];
    assert(rn_bind_dispatch_args(vk, NULL, d, NULL, 1, kind, mi, cnt, av, temps, NULL) != nil);

    // 2. Writable unaligned storage buffer bounces to offset 0 and copies back.
    RNComputeBounce bounces[RN_VK_MAX_BINDINGS];
    unsigned bounceCount = 0;
    assert(rn_bind_dispatch_args_ex(vk, NULL, d, NULL, 1, kind, mi, cnt, av, temps, NULL, bounces, &bounceCount) == nil);
    assert(bounceCount == 1 && bounces[0].writable && bounces[0].off == unalignedOff && bounces[0].size == total - unalignedOff);
    assert(av[0].buffer == bounces[0].tmp && av[0].offset == 0);
    uint8_t *tmpPtr = rn_vk_buffer_contents(bounces[0].tmp);
    assert(tmpPtr);
    for (size_t i = 0; i < bounces[0].size; i++) assert(tmpPtr[i] == (uint8_t)((unalignedOff + i) * 3 + 7));
    tmpPtr[0] = 0xAA; tmpPtr[1] = 0x55; tmpPtr[bounces[0].size - 1] = 0xEE;
    assert(rn_copy_back_compute_bounces(vk, NULL, bounces, bounceCount) == nil);
    rn_finish_uploads(vk, temps, YES);
    [temps removeAllObjects];
    assert(host[unalignedOff - 1] == (uint8_t)((unalignedOff - 1) * 3 + 7));
    assert(host[unalignedOff] == 0xAA && host[unalignedOff + 1] == 0x55 && host[total - 1] == 0xEE);

    // 3. Read-only unaligned uniform buffer bounces to offset 0 with writable == NO and does not copy back.
    unsigned ukind[1] = {RN_VK_UNIFORM_BUFFER};
    host[unalignedOff] = 0x11;
    assert(rn_bind_dispatch_args_ex(vk, NULL, d, NULL, 1, ukind, mi, cnt, av, temps, NULL, bounces, &bounceCount) == nil);
    assert(bounceCount == 1 && !bounces[0].writable && av[0].offset == 0);
    ((uint8_t *)rn_vk_buffer_contents(bounces[0].tmp))[0] = 0x99;
    assert(rn_copy_back_compute_bounces(vk, NULL, bounces, bounceCount) == nil);
    rn_finish_uploads(vk, temps, YES);
    [temps removeAllObjects];
    assert(host[unalignedOff] == 0x11);

    // 4. Compatible same-buffer alias (1182 and 1182 + al) shares a single bounce buffer.
    d->bufs[1] = mtlBuf;
    d->offs[1] = unalignedOff + al;
    d->bufMask = 3u;
    assert(rn_bind_dispatch_args_ex(vk, NULL, d, NULL, 2, kind, mi, cnt, av, temps, NULL, bounces, &bounceCount) == nil);
    assert(bounceCount == 1 && av[0].buffer == av[1].buffer && av[0].offset == 0 && av[1].offset == al);
    rn_finish_uploads(vk, temps, YES);
    [temps removeAllObjects];

    // 5. Incompatible writable same-buffer alias (1182 vs 1200) is refused explicitly.
    d->offs[1] = 1200;
    NSString *aliasErr = rn_bind_dispatch_args_ex(vk, NULL, d, NULL, 2, kind, mi, cnt, av, temps, NULL, bounces, &bounceCount);
    assert(aliasErr && [aliasErr containsString:@"incompatible offset alignment"]);
    rn_finish_uploads(vk, temps, YES);
    rn_vk_buffer_destroy(vk, raw);
    mtlBuf->b = NULL;
    puts("unaligned-compute-bounce: PASS");
    return 0;
}

int main(int argc, char **argv, char **envp) {
    if (argc == 3 && (!strcmp(argv[1], "--atlas-updates") || !strcmp(argv[1], "--capture-pressure") ||
                      !strcmp(argv[1], "--surface-writeback") || !strcmp(argv[1], "--probe-switches") ||
                      !strcmp(argv[1], "--bench-blit-frames") || !strcmp(argv[1], "--buffer-blits") ||
                      !strcmp(argv[1], "--bench-buffer-init"))) {
        const BOOL probe = !strcmp(argv[1], "--probe-switches");
        if (probe) setenv("RN_VK_IMAGE_CACHE_MB", "8", 1);
        if (!rn_test_swiftshader_dir(argv[2])) return 2;
        setenv("RN_METAL_COMPUTE", "1", 1);
        alarm(60);
        @autoreleasepool {
            id<MTLDevice> device = rn_test_metal3_device();
            rn_vk *vk = rn_vk_shared();
            if (!vk || !strstr(rn_vk_device_name(vk), "SwiftShader")) return 2;
            printf("ICD: %s\n", rn_vk_device_name(vk));
            if (probe) return probe_perf_switches(vk);
            if (!strcmp(argv[1], "--buffer-blits")) { test_buffer_blit_runs(device); return 0; }
            if (!strcmp(argv[1], "--surface-writeback")) {
                test_surface_writeback(device, vk);
                test_caret_surface(device);
                return 0;
            }
            if (!strcmp(argv[1], "--atlas-updates")) return rn_mtl_atlas_bench(device);
            if (!strcmp(argv[1], "--bench-buffer-init")) {
                const unsigned sizes[] = {256, 64u << 10, 128u << 10, 1000u << 10, 1u << 20, 4u << 20, 8u << 20};
                for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) @autoreleasepool {
                    bench_buffer_init(device, sizes[i], NO);
                    bench_buffer_init(device, sizes[i], YES);
                }
                return 0;
            }
            if (!strcmp(argv[1], "--bench-blit-frames")) {
                if (!rn_env_flags()->gpuBlits || !rn_env_flags()->gpuSync) return 2;
                const unsigned sizes[] = {1, 8, 32, 128, 1024, 4096};
                for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) @autoreleasepool {
                    bench_blit_frames(device, sizes[i], NO, NO);
                    if (sizes[i] > 1 && sizes[i] <= 1024) bench_blit_frames(device, sizes[i], YES, NO);
                    if (sizes[i] >= 128) bench_blit_frames(device, sizes[i], NO, YES);
                }
                id<MTLCommandQueue> queue = [device newCommandQueue];
                for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) @autoreleasepool {
                    bench_blit_runs(queue, sizes[i], NO, NO);
                    bench_blit_runs(queue, sizes[i], YES, NO);
                    if (sizes[i] > 1) bench_blit_runs(queue, sizes[i], NO, YES);
                }
                return 0;
            }
            int rc = capturePressure(device, ^{
                __atomic_store_n(&rn_vk_imgstat[0], 0, __ATOMIC_RELAXED);
                __atomic_store_n(&rn_vk_imgstat[1], 0, __ATOMIC_RELAXED);
                __atomic_store_n(&rn_vk_bufstat[0], 0, __ATOMIC_RELAXED);
            });
            printf("rn_cache images_new=%llu images_reused=%llu buffers_reused=%llu\n",
                   __atomic_load_n(&rn_vk_imgstat[1], __ATOMIC_RELAXED), __atomic_load_n(&rn_vk_imgstat[0], __ATOMIC_RELAXED),
                   __atomic_load_n(&rn_vk_bufstat[0], __ATOMIC_RELAXED));
            return rc;
        }
    }
    if (argc == 3 && (!strcmp(argv[1], "--video-plane-import") || !strcmp(argv[1], "--video-plane-import-radv")))
        return video_plane_import_main(argv[2], !strcmp(argv[1], "--video-plane-import-radv"));
    // These host-only modes return before the default lifecycle entry point.
    if (argc > 1 && (!strncmp(argv[1], "--bench-", 8) || !strcmp(argv[1], "--read-library") ||
                     !strcmp(argv[1], "--inline-air") || !strcmp(argv[1], "--inline-air-unavailable") ||
                     !strcmp(argv[1], "--signal-shared-event") || !strcmp(argv[1], "--type=gpu-process"))) {
        if (setenv("RN_VK_DIR", "/nonexistent/rednavi/host-no-icd", 1)) return 2;
    }
    if (argc == 2 && !strcmp(argv[1], "--bench-pso-cache")) {
        puts("p50/p95 microseconds: 31 samples after 4 warmups; 128 lookups per sample, 1 eviction per sample");
        for (unsigned i = 0; i < 2; i++) {
            const unsigned sizes[] = {1, 16, 256, i ? RN_MTL_COMPUTE_PSO_CACHE_CAP : RN_MTL_RENDER_PSO_CACHE_CAP};
            for (unsigned j = 0; j < 4; j++) @autoreleasepool { bench_pso_cache(!i, sizes[j]); }
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--bench-frame-conflict")) {
        @autoreleasepool {
            bench_frame_conflict(1, 1, YES, NO);
            bench_frame_conflict(128, 1, YES, NO);
            bench_frame_conflict(128, 1, NO, NO);
            bench_frame_conflict(1, 128, YES, NO);
            bench_frame_conflict(128, 1, YES, YES);
            bench_frame_conflict(128, 1, NO, YES);
            bench_frame_conflict(1, 128, NO, YES);
            bench_frame_conflict(1, 1, NO, YES);
            bench_frame_conflict(128, 128, YES, YES);
            const unsigned sizes[] = {4, 8, 31, 32, 64, 127, 128, 256, 512, 1024, 4096};
            for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
                bench_range_checks(sizes[i], NO, RNBenchDisjoint);
                bench_range_checks(sizes[i], YES, RNBenchDisjoint);
                if (sizes[i] >= 128) {
                    bench_range_checks(sizes[i], NO, RNBenchFirstHit);
                    bench_range_checks(sizes[i], YES, RNBenchFirstHit);
                    bench_range_checks(sizes[i], YES, RNBenchSeparate);
                }
            }
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--bench-pass-retention")) {
        @autoreleasepool {
            exercise_pass_retention(8, 8192, YES);
            exercise_pass_retention(64, 8192, YES);
            exercise_pass_retention(256, 8192, YES);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--bench-buffer-reservations")) {
        @autoreleasepool {
            bench_buffer_reservations(4, 1);
            bench_buffer_reservations(64, 1);
            bench_buffer_reservations(8, 64);
            bench_buffer_reservations(64, 16);
            bench_buffer_reservations(128, 16);
            const unsigned sizes[] = {1, 4, 8, 32, 64, 128, 256, 512, 1024, 4096};
            for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) {
                bench_range_reservations(sizes[i], NO);
                if (sizes[i] != 1) bench_range_reservations(sizes[i], YES);
            }
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--bench-draw-recording")) {
        for (unsigned mode = 0; mode < 3; mode++) {
            bench_draw_recording(32, mode);
            bench_draw_recording(4096, mode);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--bench-parallel-merge")) {
        bench_parallel_merge(256, 0);
        bench_parallel_merge(192, 32);
        bench_parallel_merge(160, 160);
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "--metal-archive")) return metal_archive_main(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 7 && !strcmp(argv[1], "--metal-native-dynamic")) return metal_native_dynamic_main(argv[2], argv[3], argv[4], argv[5], argv[6]);
    if (argc == 4 && !strcmp(argv[1], "--quartzcore-luma")) return quartzcore_luma_main(argv[2], argv[3]);
    if (argc == 6 && !strcmp(argv[1], "--metal-icb")) return metal_icb_main(argv[2], argv[3], argv[4], argv[5]);
    if (argc == 3 && !strcmp(argv[1], "--signal-shared-event")) return signal_shared_event_from_child(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--type=gpu-process") && !strcmp(argv[2], "--chromium-gpu-own-argv")) return chromium_gpu_own_argv_child();
    if (argc >= 2 && !strcmp(argv[1], "--hazard-graph")) {
        if (argc == 3) return hazard_graph_main(argv[2]);
        fprintf(stderr, "usage: %s --hazard-graph DIR\n", argv[0]);
        return 2;
    }
    if (argc >= 2 && (!strcmp(argv[1], "--surface-cache-owner") || !strcmp(argv[1], "--surface-cache-owner-radv"))) {
        if (argc == 3) return surface_cache_owner_main(argv[2], !strcmp(argv[1], "--surface-cache-owner-radv"));
        fprintf(stderr, "usage: %s %s DIR\n", argv[0], argv[1]);
        return 2;
    }
    if (argc == 3 && (!strcmp(argv[1], "--composite") || !strcmp(argv[1], "--composite-radv") ||
                      !strcmp(argv[1], "--composite-timing-radv") || !strcmp(argv[1], "--composite-stages-radv") ||
                      !strcmp(argv[1], "--composite-split-radv"))) {
        const BOOL stages = !strcmp(argv[1], "--composite-stages-radv");
        return composite_main(argv[2], strcmp(argv[1], "--composite") != 0,
                              stages || !strcmp(argv[1], "--composite-timing-radv"), stages,
                              !strcmp(argv[1], "--composite-split-radv"));
    }
    if (argc == 3 && !strcmp(argv[1], "--video-device-radv")) return video_device_main(argv[2]);
    if (argc == 3 && (!strcmp(argv[1], "--display-pipe") || !strcmp(argv[1], "--display-pipe-radv")))
        return pipe_handoff_main(argv[2], !strcmp(argv[1], "--display-pipe-radv"), NO);
    if (argc == 3 && !strcmp(argv[1], "--display-pipe-timing-radv")) return pipe_handoff_main(argv[2], YES, YES);
    if (argc == 3 && (!strcmp(argv[1], "--lease-import") || !strcmp(argv[1], "--lease-import-radv")))
        return lease_import_main(argv[2], !strcmp(argv[1], "--lease-import-radv"));
    if (argc == 3 && !strcmp(argv[1], "--surface-dma-seed-radv")) return surface_dma_seed_main(argv[2]);
    if (argc >= 2 && (!strcmp(argv[1], "--shared-publish-failure") || !strcmp(argv[1], "--shared-publish-failure-radv"))) {
        if (argc == 3) return shared_publish_failure_main(argv[2], !strcmp(argv[1], "--shared-publish-failure-radv"));
        fprintf(stderr, "usage: %s %s DIR\n", argv[0], argv[1]);
        return 2;
    }
    if (argc >= 2 && (!strcmp(argv[1], "--texture-dependency") || !strcmp(argv[1], "--texture-dependency-radv"))) {
        if (argc == 3) return texture_dependency_main(argv[2], !strcmp(argv[1], "--texture-dependency-radv"));
        fprintf(stderr, "usage: %s %s DIR\n", argv[0], argv[1]);
        return 2;
    }
    if (argc >= 2 && !strcmp(argv[1], "--linked-compute")) {
        if (argc != 5) { fprintf(stderr, "usage: %s --linked-compute KERNEL.bc DEFINITIONS.bc DIR\n", argv[0]); return 2; }
        return linked_compute_main(argv[2], argv[3], argv[4]);
    }
    if (argc == 3 && !strcmp(argv[1], "--read-library")) return read_library(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--inline-air")) return inline_air_main(argv[2], YES);
    if (argc >= 2 && !strcmp(argv[1], "--inline-execute") && argc != 4) {
        fprintf(stderr, "usage: %s --inline-execute fixture.bc DIR\n", argv[0]);
        return 2;
    }
    if (argc == 4 && !strcmp(argv[1], "--inline-execute")) return inline_execute_main(argv[2], argv[3]);
    if (argc >= 2 && !strcmp(argv[1], "--air-fetch") && argc != 4) { fprintf(stderr, "usage: %s --air-fetch fetch.bc DIR\n", argv[0]); return 2; }
    if (argc >= 2 && !strcmp(argv[1], "--ordered-fetch-unavailable") && argc != 3) { fprintf(stderr, "usage: %s --ordered-fetch-unavailable DIR\n", argv[0]); return 2; }
    if (argc >= 2 && !strcmp(argv[1], "--metal-fetch") && argc != 5) { fprintf(stderr, "usage: %s --metal-fetch vert.bc frag.bc DIR\n", argv[0]); return 2; }
    if (argc >= 2 && !strcmp(argv[1], "--metal-msaa") && argc != 5) { fprintf(stderr, "usage: %s --metal-msaa vert.bc frag.bc DIR\n", argv[0]); return 2; }
    if (argc >= 2 && !strcmp(argv[1], "--depth-blit") && argc != 3) { fprintf(stderr, "usage: %s --depth-blit DIR\n", argv[0]); return 2; }
    if (argc == 3 && !strcmp(argv[1], "--depth-blit")) return depth_blit_main(argv[2]);
    if (argc >= 2 && !strcmp(argv[1], "--depth-pass") && argc != 3) { fprintf(stderr, "usage: %s --depth-pass DIR\n", argv[0]); return 2; }
    if (argc >= 2 && (!strcmp(argv[1], "--compute-grid") || !strcmp(argv[1], "--compute-grid-radv"))) {
        if (argc != 4) { fprintf(stderr, "usage: %s %s grid.bc DIR\n", argv[0], argv[1]); return 2; }
        return compute_grid_main(argv[2], argv[3], !strcmp(argv[1], "--compute-grid-radv"));
    }
    if (argc >= 2 && (!strcmp(argv[1], "--apple-msaa") || !strcmp(argv[1], "--apple-msaa-radv"))) {
        if (argc == 5) return apple_msaa_main(argv[2], argv[3], argv[4], !strcmp(argv[1], "--apple-msaa-radv"));
        fprintf(stderr, "usage: %s %s FILE.metallib SEED.bc DIR\n", argv[0], argv[1]);
        return 2;
    }
    if (argc >= 2 && !strcmp(argv[1], "--depth-compare") && (argc < 4 || argc > 5 || (argc == 5 && strcmp(argv[4], "function-unreported")))) { fprintf(stderr, "usage: %s --depth-compare compare.bc DIR [function-unreported]\n", argv[0]); return 2; }
    if (argc >= 4 && !strcmp(argv[1], "--depth-compare")) return depth_compare_main(argv[2], argv[3], argc == 4);
    if (argc >= 2 && !strcmp(argv[1], "--kernel-facts") && (argc < 4 || argc > 5 || (argc == 5 && strcmp(argv[4], "unreported")))) { fprintf(stderr, "usage: %s --kernel-facts facts.bc DIR [unreported]\n", argv[0]); return 2; }
    if (argc >= 4 && !strcmp(argv[1], "--kernel-facts")) return kernel_facts_main(argv[2], argv[3], argc == 4);
    if (argc == 3 && !strcmp(argv[1], "--depth-pass")) return depth_pass_main(argv[2]);
    if (argc == 5 && !strcmp(argv[1], "--metal-msaa")) return metal_msaa_main(argv[2], argv[3], argv[4]);
    if (argc == 5 && !strcmp(argv[1], "--metal-fetch")) return metal_fetch_main(argv[2], argv[3], argv[4]);
    if (argc == 4 && !strcmp(argv[1], "--air-fetch")) return air_fetch_main(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "--unaligned-compute-bounce")) return unaligned_compute_bounce_main(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--ordered-fetch-unavailable")) return ordered_fetch_unavailable_main(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--inline-air-unavailable")) return inline_air_main(argv[2], NO);
#if __has_include(<Metal/MTLIOCommandQueue.h>)
    if (argc == 3 && !strcmp(argv[1], "--metal-io")) {
        if (@available(macOS 13.0, *)) {
            if (!rn_test_swiftshader_dir(argv[2])) return 2;
            setenv("RN_METAL_COMPUTE", "1", 1);
            alarm(30);
            @autoreleasepool { test_metal_io(YES); test_metal_shared_texture(); }
            return 0;
        }
        return 2;
    }
#endif
    // Pure host mode must not accidentally load a system-installed Vulkan ICD.
    if (setenv("RN_VK_DIR", "/nonexistent/rednavi/host-no-icd", 1)) return 2;
    alarm(15);
    @autoreleasepool {
        assert(rn_async_frames_enabled());
#if __has_include(<Metal/MTLIOCommandQueue.h>)
        if (@available(macOS 13.0, *)) test_metal_io(NO);
#endif
#if __has_include(<Metal/MTLResidencySet.h>)
        if (@available(macOS 15.0, *)) test_metal3_residency();
#endif
        test_icb_contract();
        test_callbacks();
        test_submitted();
        test_pipe_coverage();
        test_handoff_diagnostics();
        test_composite_bins();
#if __has_include(<Metal/MTL4CommandQueue.h>)
        test_metal4_recording();
        test_metal4_compute_bindings();
        test_metal4_required_threadgroup();
        test_metal4_texture_view_pool();
        test_metal4_pass_pipeline_formats();
        test_metal4_color_attachment_mapping();
        test_metal4_texture_blits();
        test_metal4_indirect_draws();
        test_metal4_vertex_strides_and_visibility();
        test_metal4_timestamp_heap();
#endif
        test_reservation();
        test_async_compute_frame_reservation();
        test_texture_idle_and_surface_reads();
        test_staging_upload_publication();
        test_event_boundaries();
        test_surface_dma_storage();
        test_surface_dma_fallback();
        test_scanout_finish_result();
        test_scanout_mode_change();
        test_iosurface_rows();
        test_swizzle_and_encoder_fixes();
        test_tier1_metal_features();
        test_dawn_events_and_async_compile();
        test_gate_policy();
        test_chromium_gpu_admission(argv[0], envp);
        test_sim_env_admission();
        test_aggregate_selector_refusal();
        test_desktop_ui_spi_fixes();
        test_display_role_and_quarantine_ledger();
        test_blit_overlap_and_alignment();
        test_default_library_and_gl_carrier_errors();
        test_video_format_config();
        test_vt_bridge_lazy_policy();
        test_iosurface_alive_probe();
        test_pso_cache_keys_and_lru();
        test_stage_bindings();
        test_render_constants();
        test_descriptor_array_reflection();
        test_slot_ranges();
        test_whole_level_copies();
        test_compare_sampler_scan();
        test_encoder_execution_status();
        test_texel_backing_in_no_copy_set();
        test_metal_function_metadata();
        test_metallib_without_caps();
        test_embedded_function_lookup();
        test_pipeline_link_refusal();
        test_function_constant_storage();
        test_inline_descriptor_encoder();
        test_counter_op_import_segment();
        test_shared_event_listeners();
        test_cross_process_event_listeners(argv[0], envp);
        test_sync_dependency_contract();
        test_frame_hazard_matrix();
        test_blit_run_boundaries();
        test_imported_nocopy_scatter();
        test_buffer_range_hazards();
        test_buffer_reservation_lifetime();
        test_large_buffer_range_hazards();
        test_disjoint_buffer_sets();
        test_indexed_buffer_sets();
        test_sparse_draw_masks_and_nocopy();
        test_input_attachment_index();
        assert(rn_air_mix_features(1234, 0) == 1234 && rn_air_mix_features(1234, RN_AIR_VK_ORDERED_COLOR) != 1234);   // old keys stay, ordered mode gets its own
        test_parallel_render_encoder();
        test_flat_draw_slab_and_retained_resources();
        exercise_pass_retention(65, 3, NO);
        test_parallel_fences();
        test_queued_drawable_presents();
        test_failed_drawable_release();
        test_metal3_full_features();
        test_native_driver_metal_gap_closures();
        test_inline_retire_ordering_and_handlers();
        test_async_compute_frame_reservation();
        test_merged_mtl3_bugfix_regressions();
        test_vm_cache_and_render_area_descriptor();
        test_draw_stage_and_resource_generations();
        test_phase1_icb_tile_and_mtl4_regressions();
        test_audit_metal_regressions();
        test_unaligned_compute_bounce_helpers();
        puts("Metal callbacks, frame conflicts, event boundaries, 4K IOSurface damage, gate policy, lazy VT bridge, and IOSurface alive probe: PASS");
    }
    return 0;
}
