// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

// The initial Metal 4 path records buffer transfers into the existing Metal
// backend. Each Metal 4 queue serializes submissions through GPU retirement.
static void rn_mtl4_require(BOOL valid, NSString *reason) {
    if (!valid) [NSException raise:NSInvalidArgumentException format:@"%@", reason];
}

@interface RNMetal4Allocator : NSObject <MTL4CommandAllocator> {
@public
    BOOL encoding;
    NSUInteger recordings;
}
@property (readonly) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label;
@end

@implementation RNMetal4Allocator
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label {
    if ((self = [super init])) {
        _device = device;
        _label = [label copy];
    }
    return self;
}
- (uint64_t)allocatedSize { return 0; }  // The legacy recorder owns its own storage.
- (void)reset {
    @synchronized (_device) {
        rn_mtl4_require(recordings == 0, @"Allocator still has outstanding command buffers");
    }
}
@end

@interface RNMetal4Recording : NSObject {
@public
    RNMetal4Allocator *allocator;
    RedNaviMTLCommandBuffer *commands;
    BOOL sealed;
}
@end

@implementation RNMetal4Recording
- (void)dealloc {
    @synchronized (allocator.device) {
        if (!sealed) allocator->encoding = NO;
        allocator->recordings--;
    }
}
@end

@interface RNMetal4CommandBuffer : NSObject <MTL4CommandBuffer> {
@public
    RNMetal4Recording *recording;
    BOOL encoderOpen;
}
@property (readonly) id<MTLDevice> device;
@property (nullable, copy, atomic) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device;
@end

@interface RNMetal4TransferEncoder : NSObject <MTL4ComputeCommandEncoder>
@property (nullable, copy, atomic) NSString *label;
@property (nullable, readonly, nonatomic) id<MTL4CommandBuffer> commandBuffer;
- (instancetype)initWithCommandBuffer:(RNMetal4CommandBuffer *)commandBuffer
                               backing:(id<MTLBlitCommandEncoder>)backing;
@end

static BOOL rn_mtl4_buffer_range(id<MTLBuffer> resource, id<MTLDevice> device,
                                NSUInteger offset, NSUInteger size) {
    if (![resource isKindOfClass:[RedNaviMTLBuffer class]]) return NO;
    RedNaviMTLBuffer *buffer = (RedNaviMTLBuffer *)resource;
    return buffer->dev == device && offset <= buffer->len && size <= buffer->len - offset;
}

@implementation RNMetal4TransferEncoder {
    __weak RNMetal4CommandBuffer *_owner;
    id<MTLBlitCommandEncoder> _backing;
}
- (instancetype)initWithCommandBuffer:(RNMetal4CommandBuffer *)commandBuffer
                               backing:(id<MTLBlitCommandEncoder>)backing {
    if ((self = [super init])) {
        _owner = commandBuffer;
        _backing = backing;
    }
    return self;
}
- (nullable id<MTL4CommandBuffer>)commandBuffer { return _owner; }
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id<MTLBuffer>)destination destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Encoder has ended");
    rn_mtl4_require(rn_mtl4_buffer_range(source, owner.device, sourceOffset, size) &&
                    rn_mtl4_buffer_range(destination, owner.device, destinationOffset, size),
                    @"Buffer range or device is invalid");
    if (size) [_backing copyFromBuffer:source sourceOffset:sourceOffset toBuffer:destination
                     destinationOffset:destinationOffset size:size];
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Encoder has ended");
    rn_mtl4_require(range.length && rn_mtl4_buffer_range(buffer, owner.device, range.location, range.length),
                    @"Fill range or buffer device is invalid");
    [_backing fillBuffer:buffer range:range value:value];
}
- (void)endEncoding {
    RNMetal4CommandBuffer *owner = _owner;
    @synchronized (owner.device) {
        rn_mtl4_require(owner && _backing, @"Encoder has ended");
        _backing.label = self.label;
        [_backing endEncoding];
        _backing = nil;
        _owner = nil;
        owner->encoderOpen = NO;
    }
}
@end

@implementation RNMetal4CommandBuffer
- (instancetype)initWithDevice:(id<MTLDevice>)device {
    if ((self = [super init])) _device = device;
    return self;
}
- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator {
    rn_mtl4_require([allocator isKindOfClass:[RNMetal4Allocator class]] && allocator.device == _device,
                    @"Allocator belongs to another device");
    RNMetal4Allocator *backing = (RNMetal4Allocator *)allocator;
    @synchronized (_device) {
        rn_mtl4_require(!recording && !backing->encoding, @"Command buffer or allocator is already in use");
        recording = [RNMetal4Recording new];
        recording->commands = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:_device
                                                              executionQueue:nil handlers:nil];
        recording->allocator = backing;
        backing->encoding = YES;
        backing->recordings++;
    }
}
- (void)beginCommandBufferWithAllocator:(id<MTL4CommandAllocator>)allocator
                               options:(MTL4CommandBufferOptions *)options {
    rn_mtl4_require(!options.logState, @"Metal 4 shader logging is unavailable");
    [self beginCommandBufferWithAllocator:allocator];
}
- (nullable id<MTL4ComputeCommandEncoder>)computeCommandEncoder {
    @synchronized (_device) {
        rn_mtl4_require(recording && !recording->sealed && !encoderOpen,
                        @"Command buffer is not ready to start encoding");
        encoderOpen = YES;
        return [[RNMetal4TransferEncoder alloc] initWithCommandBuffer:self
                                                              backing:[recording->commands blitCommandEncoder]];
    }
}
- (void)endCommandBuffer {
    @synchronized (_device) {
        rn_mtl4_require(recording && !recording->sealed && !encoderOpen,
                        @"Command buffer is not ready to end");
        recording->commands.label = self.label;
        recording->sealed = YES;
        recording->allocator->encoding = NO;
    }
}
- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor {
    return nil;
}
@end

@interface RNMetal4Queue : NSObject <MTL4CommandQueue>
@property (readonly) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label;
@end

@implementation RNMetal4Queue {
    dispatch_queue_t _worker;
    BOOL _failed; // Only touched by the queue worker.
}
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label {
    if ((self = [super init])) {
        _device = device;
        _label = [label copy];
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_autorelease_frequency(
            DISPATCH_QUEUE_SERIAL, DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
        _worker = dispatch_queue_create("org.rednavi.metal4.queue", attr);
    }
    return self;
}
- (void)execute:(RedNaviMTLCommandBuffer *)commands {
    if (_failed) return;
    // Keep the backend on its synchronous retirement path while this worker
    // provides asynchronous submission to callers of the Metal 4 queue.
    commands->completionHandlers = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    [commands commit];
    _failed = commands.status == MTLCommandBufferStatusError;
}
- (void)commit:(const id<MTL4CommandBuffer> _Nonnull [_Nonnull])commandBuffers count:(NSUInteger)count {
    if (!count) return;
    @synchronized (_device) {
        NSMutableOrderedSet<RNMetal4CommandBuffer *> *buffers = [NSMutableOrderedSet orderedSet];
        for (NSUInteger i = 0; i < count; i++) {
            id<MTL4CommandBuffer> candidate = commandBuffers[i];
            rn_mtl4_require([candidate isKindOfClass:[RNMetal4CommandBuffer class]] &&
                            candidate.device == _device, @"Command buffer belongs to another device");
            RNMetal4CommandBuffer *buffer = (RNMetal4CommandBuffer *)candidate;
            rn_mtl4_require(buffer->recording && buffer->recording->sealed && ![buffers containsObject:buffer],
                            @"Each command buffer must be ended and submitted once");
            [buffers addObject:buffer];
        }
        NSMutableArray<RNMetal4Recording *> *batch = [NSMutableArray arrayWithCapacity:count];
        for (RNMetal4CommandBuffer *buffer in buffers) {
            [batch addObject:buffer->recording];
            buffer->recording = nil;
        }
        dispatch_async(_worker, ^{
            for (RNMetal4Recording *item in batch) [self execute:item->commands];
            [batch removeAllObjects];
        });
    }
}
- (void)commit:(const id<MTL4CommandBuffer> _Nonnull [_Nonnull])commandBuffers count:(NSUInteger)count
       options:(MTL4CommitOptions *)options {
    rn_mtl4_require(!options, @"Metal 4 commit feedback is unavailable");
    [self commit:commandBuffers count:count];
}
- (void)enqueueEvent:(id<MTLEvent>)event value:(uint64_t)value wait:(BOOL)wait {
    rn_mtl4_require([event isKindOfClass:[RedNaviMTLSharedEvent class]] && event.device == _device,
                    @"Event belongs to another device");
    RedNaviMTLCommandBuffer *commands = [[RedNaviMTLCommandBuffer alloc] initWithQueue:nil device:_device
                                                                      executionQueue:nil handlers:nil];
    if (wait) [commands encodeWaitForEvent:event value:value];
    else [commands encodeSignalEvent:event value:value];
    dispatch_async(_worker, ^{ [self execute:commands]; });
}
- (void)signalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    [self enqueueEvent:event value:value wait:NO];
}
- (void)waitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    [self enqueueEvent:event value:value wait:YES];
}
@end

static BOOL rn_mtl4_enabled(NSError * _Nullable * _Nullable error) {
    const char *optIn = getenv("RN_MTL_EXPERIMENTAL_METAL4");
    if (optIn && !strcmp(optIn, "1") && rn_gate() && rn_vk_is_navi33(rn_vk_shared())) return YES;
    if (error) *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                           code:MTLCommandBufferErrorInternal
                                       userInfo:@{NSLocalizedDescriptionKey:
                                           @"Experimental Metal 4 requires an admitted process and the Navi 33 RADV device"}];
    return NO;
}

static void rn_mtl4_install(Class cls) {
    // The Objective-C new method family hands the caller a retained result.
    class_addMethod(cls, @selector(newMTL4CommandQueue), imp_implementationWithBlock(^uintptr_t(id device) {
        return rn_mtl4_enabled(NULL) ?
            (uintptr_t)CFBridgingRetain([[RNMetal4Queue alloc] initWithDevice:device label:nil]) : 0;
    }), "@@:");
    class_addMethod(cls, @selector(newMTL4CommandQueueWithDescriptor:error:),
                    imp_implementationWithBlock(^uintptr_t(id device, MTL4CommandQueueDescriptor *descriptor, NSError * _Nullable * _Nullable error) {
        if (!rn_mtl4_enabled(error)) return 0;
        if (descriptor.feedbackQueue) {
            if (error) *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                                   code:MTLCommandBufferErrorInternal
                                               userInfo:@{NSLocalizedDescriptionKey: @"Metal 4 commit feedback is unavailable"}];
            return 0;
        }
        return (uintptr_t)CFBridgingRetain([[RNMetal4Queue alloc] initWithDevice:device label:descriptor.label]);
    }), "@@:@^@");
    class_addMethod(cls, @selector(newCommandAllocator), imp_implementationWithBlock(^uintptr_t(id device) {
        return rn_mtl4_enabled(NULL) ?
            (uintptr_t)CFBridgingRetain([[RNMetal4Allocator alloc] initWithDevice:device label:nil]) : 0;
    }), "@@:");
    class_addMethod(cls, @selector(newCommandAllocatorWithDescriptor:error:),
                    imp_implementationWithBlock(^uintptr_t(id device, MTL4CommandAllocatorDescriptor *descriptor, NSError * _Nullable * _Nullable error) {
        return rn_mtl4_enabled(error) ?
            (uintptr_t)CFBridgingRetain([[RNMetal4Allocator alloc] initWithDevice:device label:descriptor.label]) : 0;
    }), "@@:@^@");
    class_addMethod(cls, @selector(newCommandBuffer), imp_implementationWithBlock(^uintptr_t(id device) {
        return rn_mtl4_enabled(NULL) ?
            (uintptr_t)CFBridgingRetain([[RNMetal4CommandBuffer alloc] initWithDevice:device]) : 0;
    }), "@@:");
}

NS_ASSUME_NONNULL_END
