// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

// Metal 4 encoders record work into the existing RADV-backed command stream.
static void rn_mtl4_require(BOOL valid, NSString *reason) {
    if (!valid) [NSException raise:NSInvalidArgumentException format:@"%@", reason];
}

@interface RNMetal4AddressSpace : NSObject {
@public
    NSMutableIndexSet *addresses;
    NSMapTable<NSNumber *, RedNaviMTLBuffer *> *buffers;
    NSMapTable<NSNumber *, id> *resources;
    NSMutableIndexSet *viewPoolBases;
    NSMapTable<NSNumber *, id> *viewPools;
}
@end

@implementation RNMetal4AddressSpace
- (instancetype)init {
    if ((self = [super init])) {
        addresses = [NSMutableIndexSet new];
        buffers = [NSMapTable strongToWeakObjectsMapTable];
        resources = [NSMapTable strongToWeakObjectsMapTable];
        viewPoolBases = [NSMutableIndexSet new];
        viewPools = [NSMapTable strongToWeakObjectsMapTable];
    }
    return self;
}
@end

static char rn_mtl4_address_space_key;

// Called with the device lock held.
static RNMetal4AddressSpace *rn_mtl4_address_space(id<MTLDevice> device) {
    RNMetal4AddressSpace *space = objc_getAssociatedObject(device, &rn_mtl4_address_space_key);
    if (!space) {
        space = [RNMetal4AddressSpace new];
        objc_setAssociatedObject(device, &rn_mtl4_address_space_key, space, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return space;
}

static uint64_t rn_mtl4_publish_address(RedNaviMTLBuffer *buffer, uint64_t address) {
    if (!address || address >= NSNotFound || !buffer->len || buffer->len > NSNotFound - address) return 0;
    @synchronized (buffer->dev) {
        if (buffer->aliasable || buffer->userGone) return 0;
        if (!buffer->publishedAddress) {
            RNMetal4AddressSpace *space = rn_mtl4_address_space(buffer->dev);
            RedNaviMTLBuffer *previous = [space->buffers objectForKey:@(address)];
            if (previous && previous != buffer) return 0;
            [space->addresses addIndex:address];
            [space->buffers setObject:buffer forKey:@(address)];
            buffer->publishedAddress = address;
        }
        return buffer->publishedAddress;
    }
}

static void rn_mtl4_remove_address(RedNaviMTLBuffer *buffer) {
    @synchronized (buffer->dev) {
        const uint64_t address = buffer->publishedAddress;
        if (!address) return;
        buffer->publishedAddress = 0;
        RNMetal4AddressSpace *space = objc_getAssociatedObject(buffer->dev, &rn_mtl4_address_space_key);
        if (!space) return;
        RedNaviMTLBuffer *registered = [space->buffers objectForKey:@(address)];
        if (registered && registered != buffer) return;
        [space->addresses removeIndex:address];
        [space->buffers removeObjectForKey:@(address)];
    }
}

static RedNaviMTLBuffer * _Nullable rn_mtl4_resolve_address(id<MTLDevice> device, MTLGPUAddress address, NSUInteger *offset) {
    @synchronized (device) {
        RNMetal4AddressSpace *space = objc_getAssociatedObject(device, &rn_mtl4_address_space_key);
        if (!space || !address || address >= NSNotFound) return nil;
        const NSUInteger base = [space->addresses indexLessThanOrEqualToIndex:address];
        if (base == NSNotFound) return nil;
        RedNaviMTLBuffer *buffer = [space->buffers objectForKey:@(base)];
        if (!buffer || buffer->aliasable || buffer->userGone || address - base >= buffer->len) return nil;
        *offset = address - base;
        return buffer;
    }
}

static uint64_t rn_mtl4_reserve_resource_ids(NSUInteger count) {
    // Keep Metal 4 synthetic/view-pool IDs above bit 32 so they never collide with
    // Set 2 bindless heap IDs (RN_HEAP_TEX_ID_BASE=0x10000 / SMP=0x20000 / FT=0x30000).
    static atomic_uint_fast64_t next = 0x100000000ull;
    uint_fast64_t base = atomic_load_explicit(&next, memory_order_relaxed);
    while (count && count <= NSNotFound - base) {
        if (atomic_compare_exchange_weak_explicit(&next, &base, base + count, memory_order_relaxed, memory_order_relaxed))
            return base;
    }
    return 0;
}

static MTLResourceID rn_mtl4_publish_resource_id(id<MTLDevice> device, id resource, uint64_t *identifier, uint64_t fixedId) {
    if (!fixedId || fixedId >= NSNotFound) return (MTLResourceID){0};
    @synchronized (device) {
        RNMetal4AddressSpace *space = rn_mtl4_address_space(device);
        if (*identifier && *identifier != fixedId)
            [space->resources removeObjectForKey:@(*identifier)];
        *identifier = fixedId;
        [space->resources setObject:resource forKey:@(fixedId)];
        return (MTLResourceID){fixedId};
    }
}

static MTLResourceID rn_mtl4_publish_resource(id<MTLDevice> device, id resource, uint64_t *identifier) {
    // These IDs are resolved to fixed Vulkan descriptors while encoding a draw
    // or dispatch. They are not shader-visible Vulkan descriptor addresses.
    @synchronized (device) {
        if (!*identifier) {
            *identifier = rn_mtl4_reserve_resource_ids(1);
            if (!*identifier) return (MTLResourceID){0};
            RNMetal4AddressSpace *space = rn_mtl4_address_space(device);
            [space->resources setObject:resource forKey:@(*identifier)];
        }
        return (MTLResourceID){*identifier};
    }
}

static void rn_mtl4_remove_resource(id<MTLDevice> device, uint64_t identifier) {
    @synchronized (device) {
        RNMetal4AddressSpace *space = objc_getAssociatedObject(device, &rn_mtl4_address_space_key);
        [space->resources removeObjectForKey:@(identifier)];
    }
}

static id _Nullable rn_mtl4_resolve_resource(id<MTLDevice> device, MTLResourceID identifier) {
    @synchronized (device) {
        RNMetal4AddressSpace *space = objc_getAssociatedObject(device, &rn_mtl4_address_space_key);
        return space ? [space->resources objectForKey:@(identifier._impl)] : nil;
    }
}

NS_ASSUME_NONNULL_END
#include "rn_mtl4_texture_views.inc"
NS_ASSUME_NONNULL_BEGIN

@interface RNMetal4ArgumentTable : NSObject <MTL4ArgumentTable> {
@public
    NSUInteger bufferCount, textureCount, samplerCount;
    __weak RedNaviMTLBuffer * _Nullable buffers[RN_MTL_MAX_BUFFERS];
    MTLResourceID textureIDs[RN_MTL_MAX_TEXTURES];
    __weak RedNaviMTLSamplerState * _Nullable samplers[RN_MTL_MAX_SAMPLERS];
    NSUInteger offsets[RN_MTL_MAX_BUFFERS];
    uint32_t bufMask, strideMask, strides[RN_MTL_MAX_BUFFERS];
    rn_tex_mask texMask;
    uint16_t sampMask;
}
@property (readonly) id<MTLDevice> device;
@property (nullable, readonly, nonatomic) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device bufferCount:(NSUInteger)count textureCount:(NSUInteger)textures
                  samplerCount:(NSUInteger)samplers maxAttributeStride:(uint32_t)maxStride label:(nullable NSString *)label;
@end

@implementation RNMetal4ArgumentTable {
    uint32_t _maxAttributeStride;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device bufferCount:(NSUInteger)count textureCount:(NSUInteger)ntextures
                  samplerCount:(NSUInteger)nsamplers maxAttributeStride:(uint32_t)maxStride label:(nullable NSString *)label {
    if ((self = [super init])) {
        _device = device;
        _label = [label copy];
        bufferCount = count;
        textureCount = ntextures;
        samplerCount = nsamplers;
        _maxAttributeStride = maxStride;
    }
    return self;
}
- (void)setAddress:(MTLGPUAddress)address atIndex:(NSUInteger)index {
    [self bindAddress:address stride:MTLAttributeStrideStatic atIndex:index];
}
- (void)setAddress:(MTLGPUAddress)address attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    rn_mtl4_require(_maxAttributeStride && stride <= _maxAttributeStride,
                    @"The argument table does not support this attribute stride");
    [self bindAddress:address stride:stride atIndex:index];
}
- (void)bindAddress:(MTLGPUAddress)address stride:(NSUInteger)stride atIndex:(NSUInteger)index {
    rn_mtl4_require(index < bufferCount, @"Buffer index is outside the argument table");
    @synchronized (_device) {
        NSUInteger offset = 0;
        RedNaviMTLBuffer *buffer = rn_mtl4_resolve_address(_device, address, &offset);
        rn_mtl4_require(!address || buffer, @"GPU address is outside a live buffer on this device");
        buffers[index] = buffer;
        offsets[index] = offset;
        if (buffer) bufMask |= 1u << index;
        else bufMask &= ~(1u << index);
        if (buffer && stride != MTLAttributeStrideStatic) {
            strides[index] = (uint32_t)stride;
            strideMask |= 1u << index;
        } else {
            strideMask &= ~(1u << index);
        }
    }
}
- (void)setTexture:(MTLResourceID)identifier atIndex:(NSUInteger)index {
    rn_mtl4_require(index < textureCount, @"Texture index is outside the argument table");
    @synchronized (_device) {
        BOOL known;
        rn_mtl4_lookup_texture(_device, identifier, &known);
        rn_mtl4_require(!identifier._impl || known, @"Texture identifier is invalid for this device");
        textureIDs[index] = identifier;
        if (identifier._impl) texMask |= RN_TM_BIT(index);
        else texMask &= ~RN_TM_BIT(index);
    }
}
- (void)setSamplerState:(MTLResourceID)identifier atIndex:(NSUInteger)index {
    rn_mtl4_require(index < samplerCount, @"Sampler index is outside the argument table");
    @synchronized (_device) {
        id sampler = rn_mtl4_resolve_resource(_device, identifier);
        rn_mtl4_require(!identifier._impl || [sampler isKindOfClass:[RedNaviMTLSamplerState class]],
                        @"Sampler identifier is invalid for this device");
        samplers[index] = sampler;
        if (sampler) sampMask |= (uint16_t)(1u << index);
        else sampMask &= (uint16_t)~(1u << index);
    }
}
@end

typedef struct {
    __strong RedNaviMTLBuffer * _Nullable buffers[RN_MTL_MAX_BUFFERS];
    __strong RedNaviMTLTexture * _Nullable textures[RN_MTL_MAX_TEXTURES];
    __strong RedNaviMTLSamplerState * _Nullable samplers[RN_MTL_MAX_SAMPLERS];
    NSUInteger offsets[RN_MTL_MAX_BUFFERS];
    uint32_t bufMask, strideMask, strides[RN_MTL_MAX_BUFFERS];
    rn_tex_mask texMask;
    uint16_t sampMask;
} RNMetal4BindingSnapshot;

static void rn_mtl4_snapshot_bindings(RNMetal4ArgumentTable * _Nullable table, RNMetal4BindingSnapshot *snapshot) {
    if (!table) return;
    @synchronized (table.device) {
        for (uint32_t m = table->bufMask; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            RedNaviMTLBuffer *buffer = table->buffers[i];
            if (buffer && !buffer->aliasable && !buffer->userGone) {
                snapshot->buffers[i] = buffer;
                snapshot->offsets[i] = table->offsets[i];
                snapshot->strides[i] = table->strides[i];
                snapshot->bufMask |= 1u << i;
            }
        }
        snapshot->strideMask = table->strideMask & snapshot->bufMask;
        for (rn_tex_mask m = table->texMask; m; ) {
            const unsigned i = rn_tm_pop(&m);
            RedNaviMTLTexture *tex = rn_mtl4_lookup_texture(table.device, table->textureIDs[i], NULL);
            if (tex) {
                snapshot->textures[i] = tex;
                snapshot->texMask |= RN_TM_BIT(i);
            }
        }
        for (uint32_t m = table->sampMask; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            RedNaviMTLSamplerState *samp = table->samplers[i];
            if (samp) {
                snapshot->samplers[i] = samp;
                snapshot->sampMask |= (uint16_t)(1u << i);
            }
        }
    }
}

static void rn_mtl4_validate_bindings(const RNMetal4BindingSnapshot *snapshot, unsigned n,
                                     const unsigned *kinds, const unsigned *indices, const unsigned *counts) {
    for (unsigned i = 0; i < n; i++) {
        const unsigned kind = kinds[i] & 0xff;
        if (kind == RN_VK_STATIC_SAMPLER || kind == RN_AIR_NULL_TEXTURE || kind == RN_AIR_COLOR_INPUT ||
            kind == RN_MTL_STAGE_CONSTANTS) continue;
        const unsigned first = indices[i];
        const unsigned count = kind == RN_VK_STORAGE_MIP_CHAIN ? 1u : MAX(1u, counts[i]);
        switch (kind) {
        case RN_VK_BUFFER: case RN_VK_UNIFORM_BUFFER:
            rn_mtl4_require(first < RN_MTL_MAX_BUFFERS && count <= RN_MTL_MAX_BUFFERS - first,
                            @"Pipeline buffer range is outside the supported slots");
            for (unsigned j = 0; j < count; j++)
                rn_mtl4_require(snapshot->buffers[first + j] != nil, @"A pipeline buffer binding is missing or expired");
            break;
        case RN_VK_SAMPLED_IMAGE: case RN_VK_STORAGE_IMAGE: case RN_VK_UNIFORM_TEXEL_BUFFER:
        case RN_VK_STORAGE_TEXEL_BUFFER: case RN_VK_STORAGE_MIP_CHAIN:
            rn_mtl4_require(first < RN_MTL_MAX_TEXTURES && count <= RN_MTL_MAX_TEXTURES - first,
                            @"Pipeline texture range is outside the supported slots");
            for (unsigned j = 0; j < count; j++)
                rn_mtl4_require(snapshot->textures[first + j] != nil, @"A pipeline texture binding is missing or expired");
            break;
        case RN_VK_SAMPLER:
            rn_mtl4_require(first < RN_MTL_MAX_SAMPLERS && count <= RN_MTL_MAX_SAMPLERS - first,
                            @"Pipeline sampler range is outside the supported slots");
            for (unsigned j = 0; j < count; j++)
                rn_mtl4_require(snapshot->samplers[first + j] != nil, @"A pipeline sampler binding is missing or expired");
            break;
        default:
            rn_mtl4_require(NO, @"Metal 4 pipeline requires an unsupported binding type");
        }
    }
}

NS_ASSUME_NONNULL_END
#include "rn_mtl4_residency.inc"
NS_ASSUME_NONNULL_BEGIN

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
    NSMutableSet<RNMetal4ResidencySet *> *residencySets;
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

@interface RNMetal4CounterHeap : NSObject <MTL4CounterHeap> {
@public
    RedNaviMTLCounterSampleBuffer *samples;
    RedNaviMTLBuffer *storage;
}
@property (nullable, copy, atomic) NSString *label;
- (instancetype)initWithSamples:(RedNaviMTLCounterSampleBuffer *)sampleBuffer storage:(RedNaviMTLBuffer *)buffer;
@end

@implementation RNMetal4CounterHeap
- (instancetype)initWithSamples:(RedNaviMTLCounterSampleBuffer *)sampleBuffer storage:(RedNaviMTLBuffer *)buffer {
    if ((self = [super init])) {
        samples = sampleBuffer;
        storage = buffer;
    }
    return self;
}
- (NSUInteger)count { return samples->sampleCount_; }
- (MTL4CounterHeapType)type { return MTL4CounterHeapTypeTimestamp; }
- (nullable NSData *)resolveCounterRange:(NSRange)range {
    if (range.location > self.count || range.length > self.count - range.location) return nil;
    if (!range.length) return [NSData data];
    @synchronized (self) {
        const MTL4TimestampHeapEntry *entries = [storage contents];
        return [NSData dataWithBytes:entries + range.location length:range.length * sizeof(*entries)];
    }
}
- (void)invalidateCounterRange:(NSRange)range {
    rn_mtl4_require(range.location <= self.count && range.length <= self.count - range.location,
                    @"Counter range is outside the heap");
    if (!range.length) return;
    @synchronized (self) {
        MTL4TimestampHeapEntry *entries = [storage contents];
        memset(entries + range.location, 0, range.length * sizeof(*entries));
    }
}
@end

static RNMetal4CounterHeap *rn_mtl4_check_counter_heap(id<MTLDevice> device, id<MTL4CounterHeap> heap) {
    rn_mtl4_require([heap isKindOfClass:[RNMetal4CounterHeap class]], @"Unknown counter heap");
    RNMetal4CounterHeap *checked = (RNMetal4CounterHeap *)heap;
    rn_mtl4_require(checked->samples->dev == device, @"Counter heap belongs to another device");
    return checked;
}

static void rn_mtl4_record_timestamp(RNMetal4CommandBuffer *owner, id<MTL4CounterHeap> heap, NSUInteger index) {
    RNMetal4CounterHeap *checked = rn_mtl4_check_counter_heap(owner.device, heap);
    rn_mtl4_require(index < checked.count, @"Timestamp index is outside the heap");
    RNCounterOp *write = [RNCounterOp new];
    write->csb = checked->samples;
    write->index = (uint32_t)index;
    write->bottomOfPipe = YES;
    // Persist each timestamp to coherent storage immediately. Heap resolves
    // can then read untouched or invalidated slots without waiting on a query.
    RNCounterOp *save = [RNCounterOp new];
    save->kind = 1;
    save->csb = checked->samples;
    save->index = (uint32_t)index;
    save->count = 1;
    save->dst = checked->storage;
    save->dstOffset = index * sizeof(MTL4TimestampHeapEntry);
    [owner->recording->commands->records addObjectsFromArray:@[write, save]];
}

static BOOL rn_mtl4_barrier_needed(MTLStages after, MTLStages before, MTL4VisibilityOptions visibility) {
    const MTLStages supported = MTLStageVertex | MTLStageFragment | MTLStageDispatch | MTLStageBlit;
    rn_mtl4_require((after == MTLStageAll || !(after & ~supported)) &&
                    (before == MTLStageAll || !(before & ~supported)) &&
                    !(visibility & ~MTL4VisibilityOptionDevice), @"Barrier stages or visibility options are unavailable");
    return after && before;
}

static void rn_mtl4_add_barrier(RNMetal4CommandBuffer *owner) {
    // The legacy submit path flushes and retires the preceding batch, then
    // inserts an explicit Vulkan memory barrier on the selected queue.
    RNFenceOp *record = [RNFenceOp new];
    record->barrierOnly = YES;
    [owner->recording->commands->records addObject:record];
}

@interface RNMetal4ComputeEncoder : NSObject <MTL4ComputeCommandEncoder>
@property (nullable, copy, atomic) NSString *label;
@property (nullable, readonly, nonatomic) id<MTL4CommandBuffer> commandBuffer;
- (instancetype)initWithCommandBuffer:(RNMetal4CommandBuffer *)commandBuffer
                               backing:(RedNaviMTLCommandBuffer *)backing;
@end

static BOOL rn_mtl4_buffer_range(id<MTLBuffer> resource, id<MTLDevice> device,
                                NSUInteger offset, NSUInteger size) {
    if (![resource isKindOfClass:[RedNaviMTLBuffer class]]) return NO;
    RedNaviMTLBuffer *buffer = (RedNaviMTLBuffer *)resource;
    return buffer->dev == device && offset <= buffer->len && size <= buffer->len - offset;
}

static BOOL rn_mtl4_texture_on_device(id<MTLTexture> _Nullable texture, id<MTLDevice> device) {
    return [texture isKindOfClass:[RedNaviMTLTexture class]] && texture.device == device;
}

@implementation RNMetal4ComputeEncoder {
    __weak RNMetal4CommandBuffer *_owner;
    id<MTLBlitCommandEncoder> _blit;
    id<MTLComputeCommandEncoder> _compute;
    RNMetal4ArgumentTable *_arguments;
    RedNaviMTLComputePipelineState *_pipeline;
    MTLStages _stages;
    uint32_t _appliedBufMask;
    rn_tex_mask _appliedTexMask;
    uint16_t _appliedSampMask;
}
- (instancetype)initWithCommandBuffer:(RNMetal4CommandBuffer *)commandBuffer
                               backing:(RedNaviMTLCommandBuffer *)backing {
    if ((self = [super init])) {
        _owner = commandBuffer;
        _blit = [backing blitCommandEncoder];
        _compute = [backing computeCommandEncoder];
    }
    return self;
}
- (nullable id<MTL4CommandBuffer>)commandBuffer { return _owner; }
- (MTLStages)stages { return _stages; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _compute, @"Encoder has ended");
    rn_mtl4_require([state isKindOfClass:[RedNaviMTLComputePipelineState class]] && state.device == owner.device,
                    @"Compute pipeline belongs to another device");
    _pipeline = (RedNaviMTLComputePipelineState *)state;
    [_compute setComputePipelineState:state];
}
- (void)setArgumentTable:(nullable id<MTL4ArgumentTable>)argumentTable {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _compute, @"Encoder has ended");
    rn_mtl4_require(!argumentTable ||
                    ([argumentTable isKindOfClass:[RNMetal4ArgumentTable class]] && argumentTable.device == owner.device),
                    @"Argument table belongs to another device");
    _arguments = (RNMetal4ArgumentTable *)argumentTable;
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    rn_mtl4_require(_owner && _compute, @"Encoder has ended");
    rn_mtl4_require(index < RN_MTL_MAX_THREADGROUP && length <= UINT32_MAX && !(length % 16),
                    @"Threadgroup memory index or length is invalid");
    [_compute setThreadgroupMemoryLength:length atIndex:index];
}
- (void)applyDispatchBindingsForThreadgroup:(MTLSize)group {
    rn_mtl4_require(_owner && _compute && _pipeline, @"Dispatch needs an open encoder and a compute pipeline");
    rn_mtl4_require(rn_matches_required_threadgroup(_pipeline->requiredThreads_, group),
                    @"The threadgroup shape does not match the pipeline's requiredThreadsPerThreadgroup");
    RNMetal4BindingSnapshot snapshot = {0};
    // Weak table entries leave lifetime with the caller until encoding retains the resources.
    rn_mtl4_snapshot_bindings(_arguments, &snapshot);
    rn_mtl4_validate_bindings(&snapshot, _pipeline->nbind, _pipeline->kind, _pipeline->metalIndex, _pipeline->count);
    for (uint32_t m = snapshot.bufMask | _appliedBufMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        [_compute setBuffer:(id)snapshot.buffers[i] offset:snapshot.offsets[i] atIndex:i];
    }
    for (rn_tex_mask m = snapshot.texMask | _appliedTexMask; m; ) {
        const unsigned i = rn_tm_pop(&m);
        [_compute setTexture:(id)snapshot.textures[i] atIndex:i];
    }
    for (uint32_t m = snapshot.sampMask | _appliedSampMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        [_compute setSamplerState:(id)snapshot.samplers[i] atIndex:i];
    }
    _appliedBufMask = snapshot.bufMask;
    _appliedTexMask = snapshot.texMask;
    _appliedSampMask = snapshot.sampMask;
}
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)group {
    [self applyDispatchBindingsForThreadgroup:group];
    [_compute dispatchThreads:threads threadsPerThreadgroup:group];
    _stages |= MTLStageDispatch;
}
- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)group {
    [self applyDispatchBindingsForThreadgroup:group];
    [_compute dispatchThreadgroups:groups threadsPerThreadgroup:group];
    _stages |= MTLStageDispatch;
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(MTLGPUAddress)address threadsPerThreadgroup:(MTLSize)group {
    [self applyDispatchBindingsForThreadgroup:group];
    NSUInteger offset = 0;
    RedNaviMTLBuffer *buffer = rn_mtl4_resolve_address(_owner.device, address, &offset);
    rn_mtl4_require(buffer && !(address % 4) && sizeof(MTLDispatchThreadgroupsIndirectArguments) <= buffer->len - offset,
                    @"Indirect dispatch range is outside a live buffer or misaligned");
    [_compute dispatchThreadgroupsWithIndirectBuffer:(id)buffer indirectBufferOffset:offset threadsPerThreadgroup:group];
    _stages |= MTLStageDispatch;
}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity intoHeap:(id<MTL4CounterHeap>)heap
                              atIndex:(NSUInteger)index {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _compute, @"Encoder has ended");
    rn_mtl4_require(granularity == MTL4TimestampGranularityRelaxed || granularity == MTL4TimestampGranularityPrecise,
                    @"Unknown timestamp granularity");
    rn_mtl4_record_timestamp(owner, heap, index);
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _compute, @"Encoder has ended");
    if (rn_mtl4_barrier_needed(after, before, visibility)) rn_mtl4_add_barrier(owner);
}
- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterQueueStages:after beforeStages:before visibilityOptions:visibility];
}
- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    [self barrierAfterQueueStages:after beforeStages:before visibilityOptions:visibility];
}
- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _compute, @"Encoder has ended");
    rn_mtl4_require([fence isKindOfClass:[RedNaviMTLFence class]] && fence.device == owner.device,
                    @"Fence belongs to another device");
    if (rn_mtl4_barrier_needed(stages, MTLStageAll, MTL4VisibilityOptionDevice)) [_compute updateFence:fence];
}
- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _compute, @"Encoder has ended");
    rn_mtl4_require([fence isKindOfClass:[RedNaviMTLFence class]] && fence.device == owner.device,
                    @"Fence belongs to another device");
    if (rn_mtl4_barrier_needed(MTLStageAll, stages, MTL4VisibilityOptionDevice)) [_compute waitForFence:fence];
}
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)sourceOffset
              toBuffer:(id<MTLBuffer>)destination destinationOffset:(NSUInteger)destinationOffset
                  size:(NSUInteger)size {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _blit, @"Encoder has ended");
    rn_mtl4_require(rn_mtl4_buffer_range(source, owner.device, sourceOffset, size) &&
                    rn_mtl4_buffer_range(destination, owner.device, destinationOffset, size),
                    @"Buffer range or device is invalid");
    if (size) {
        [_blit copyFromBuffer:source sourceOffset:sourceOffset toBuffer:destination
            destinationOffset:destinationOffset size:size];
        _stages |= MTLStageBlit;
    }
}
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _blit, @"Encoder has ended");
    rn_mtl4_require(range.length && rn_mtl4_buffer_range(buffer, owner.device, range.location, range.length),
                    @"Fill range or buffer device is invalid");
    [_blit fillBuffer:buffer range:range value:value];
    _stages |= MTLStageBlit;
}
- (id<MTLBlitCommandEncoder>)textureBlitEncoder:(id<MTLTexture>)texture
                                      other:(nullable id<MTLTexture>)other {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _blit, @"Encoder has ended");
    rn_mtl4_require(rn_mtl4_texture_on_device(texture, owner.device) &&
                    (!other || rn_mtl4_texture_on_device(other, owner.device)),
                    @"Blit texture belongs to another device");
    return _blit;
}
- (void)copyFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination {
    rn_mtl4_require(destination != nil, @"Destination texture is required");
    [[self textureBlitEncoder:source other:destination] copyFromTexture:source toTexture:destination];
    _stages |= MTLStageBlit;
}
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
              toTexture:(id<MTLTexture>)destination destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    rn_mtl4_require(destination != nil, @"Destination texture is required");
    id<MTLBlitCommandEncoder> blit = [self textureBlitEncoder:source other:destination];
    if (!sliceCount || !levelCount) return;
    [blit copyFromTexture:source sourceSlice:sourceSlice sourceLevel:sourceLevel toTexture:destination
        destinationSlice:destinationSlice destinationLevel:destinationLevel sliceCount:sliceCount levelCount:levelCount];
    _stages |= MTLStageBlit;
}
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sourceSlice sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin {
    rn_mtl4_require(destination != nil, @"Destination texture is required");
    id<MTLBlitCommandEncoder> blit = [self textureBlitEncoder:source other:destination];
    [blit copyFromTexture:source sourceSlice:sourceSlice sourceLevel:sourceLevel sourceOrigin:sourceOrigin sourceSize:size
        toTexture:destination destinationSlice:destinationSlice destinationLevel:destinationLevel destinationOrigin:destinationOrigin];
    _stages |= MTLStageBlit;
}
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)rowBytes
   sourceBytesPerImage:(NSUInteger)imageBytes sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:source sourceOffset:sourceOffset sourceBytesPerRow:rowBytes sourceBytesPerImage:imageBytes
              sourceSize:size toTexture:destination destinationSlice:slice destinationLevel:level destinationOrigin:origin
                 options:MTLBlitOptionNone];
}
- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)sourceOffset sourceBytesPerRow:(NSUInteger)rowBytes
   sourceBytesPerImage:(NSUInteger)imageBytes sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
               options:(MTLBlitOption)options {
    id<MTLBlitCommandEncoder> blit = [self textureBlitEncoder:destination other:nil];
    rn_mtl4_require(rn_mtl4_buffer_range(source, _owner.device, sourceOffset, 0), @"Blit source buffer or offset is invalid");
    [blit copyFromBuffer:source sourceOffset:sourceOffset sourceBytesPerRow:rowBytes sourceBytesPerImage:imageBytes
             sourceSize:size toTexture:destination destinationSlice:slice destinationLevel:level destinationOrigin:origin
                options:options];
    _stages |= MTLStageBlit;
}
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)destination
      destinationOffset:(NSUInteger)destinationOffset destinationBytesPerRow:(NSUInteger)rowBytes
destinationBytesPerImage:(NSUInteger)imageBytes {
    [self copyFromTexture:source sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:destination
        destinationOffset:destinationOffset destinationBytesPerRow:rowBytes destinationBytesPerImage:imageBytes options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)destination
      destinationOffset:(NSUInteger)destinationOffset destinationBytesPerRow:(NSUInteger)rowBytes
destinationBytesPerImage:(NSUInteger)imageBytes options:(MTLBlitOption)options {
    id<MTLBlitCommandEncoder> blit = [self textureBlitEncoder:source other:nil];
    rn_mtl4_require(rn_mtl4_buffer_range(destination, _owner.device, destinationOffset, 0), @"Blit destination buffer or offset is invalid");
    [blit copyFromTexture:source sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:destination
        destinationOffset:destinationOffset destinationBytesPerRow:rowBytes destinationBytesPerImage:imageBytes options:options];
    _stages |= MTLStageBlit;
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture {
    id<MTLBlitCommandEncoder> blit = [self textureBlitEncoder:texture other:nil];
    rn_mtl4_require(texture.mipmapLevelCount > 1, @"Mipmap generation requires multiple mip levels");
    [blit generateMipmapsForTexture:texture];
    _stages |= MTLStageBlit;
}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    rn_mtl4_require(_owner && _blit, @"Encoder has ended");
    [_blit resetCommandsInBuffer:buffer withRange:range];
    _stages |= MTLStageBlit;
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)range
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)index {
    rn_mtl4_require(_owner && _blit, @"Encoder has ended");
    [_blit copyIndirectCommandBuffer:source sourceRange:range destination:destination destinationIndex:index];
    _stages |= MTLStageBlit;
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    rn_mtl4_require(_owner && _blit, @"Encoder has ended");
    [_blit optimizeIndirectCommandBuffer:buffer withRange:range];
    _stages |= MTLStageBlit;
}
- (void)endEncoding {
    RNMetal4CommandBuffer *owner = _owner;
    @synchronized (owner.device) {
        rn_mtl4_require(owner && _blit, @"Encoder has ended");
        _compute.label = _blit.label = self.label;
        [_compute endEncoding];
        [_blit endEncoding];
        _compute = nil;
        _blit = nil;
        _pipeline = nil;
        _arguments = nil;
        _owner = nil;
        owner->encoderOpen = NO;
    }
}
@end

NS_ASSUME_NONNULL_END
#include "rn_mtl4_render.inc"
NS_ASSUME_NONNULL_BEGIN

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
        recording->residencySets = [NSMutableSet new];
        recording->allocator = backing;
        backing->encoding = YES;
        backing->recordings++;
    }
}
- (void)useResidencySet:(id<MTLResidencySet>)set {
    [self useResidencySets:&set count:1];
}
- (void)useResidencySets:(const id<MTLResidencySet> _Nonnull [_Nonnull])sets count:(NSUInteger)count {
    @synchronized (_device) {
        rn_mtl4_require(recording && !recording->sealed, @"Command buffer must be recording");
        NSMutableSet<RNMetal4ResidencySet *> *checked = [NSMutableSet setWithCapacity:count];
        for (NSUInteger i = 0; i < count; i++) [checked addObject:rn_mtl4_check_residency_set(_device, sets[i])];
        [recording->residencySets unionSet:checked];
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
        return [[RNMetal4ComputeEncoder alloc] initWithCommandBuffer:self backing:recording->commands];
    }
}
- (void)writeTimestampIntoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index {
    @synchronized (_device) {
        rn_mtl4_require(recording && !recording->sealed && !encoderOpen,
                        @"Timestamp requires a recording command buffer with no open encoder");
        rn_mtl4_record_timestamp(self, heap, index);
    }
}
- (void)resolveCounterHeap:(id<MTL4CounterHeap>)heap withRange:(NSRange)range intoBuffer:(MTL4BufferRange)bufferRange
                 waitFence:(nullable id<MTLFence>)waitFence updateFence:(nullable id<MTLFence>)updateFence {
    @synchronized (_device) {
        rn_mtl4_require(recording && !recording->sealed && !encoderOpen,
                        @"Counter resolve requires a recording command buffer with no open encoder");
        RNMetal4CounterHeap *checked = rn_mtl4_check_counter_heap(_device, heap);
        rn_mtl4_require(range.location <= checked.count && range.length <= checked.count - range.location,
                        @"Counter range is outside the heap");
        rn_mtl4_require(!waitFence || ([waitFence isKindOfClass:[RedNaviMTLFence class]] && waitFence.device == _device),
                        @"Wait fence belongs to another device");
        rn_mtl4_require(!updateFence || ([updateFence isKindOfClass:[RedNaviMTLFence class]] && updateFence.device == _device),
                        @"Update fence belongs to another device");
        const NSUInteger bytes = range.length * sizeof(MTL4TimestampHeapEntry);
        NSUInteger offset = 0;
        RedNaviMTLBuffer *buffer = rn_mtl4_resolve_address(_device, bufferRange.bufferAddress, &offset);
        rn_mtl4_require(buffer && !(offset % sizeof(MTL4TimestampHeapEntry)) && bytes <= buffer->len - offset &&
                        (bufferRange.length == UINT64_MAX || (bytes <= bufferRange.length && bufferRange.length <= buffer->len - offset)),
                        @"Counter resolve buffer range is misaligned or outside a live buffer");
        id<MTLBlitCommandEncoder> blit = [recording->commands blitCommandEncoder];
        if (waitFence) [blit waitForFence:waitFence];
        if (bytes) [blit copyFromBuffer:(id)checked->storage sourceOffset:range.location * sizeof(MTL4TimestampHeapEntry)
                               toBuffer:(id)buffer destinationOffset:offset size:bytes];
        if (updateFence) [blit updateFence:updateFence];
        [blit endEncoding];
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
    return [self renderCommandEncoderWithDescriptor:descriptor options:MTL4RenderEncoderOptionNone];
}
- (nullable id<MTL4RenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTL4RenderPassDescriptor *)descriptor
                                                                    options:(MTL4RenderEncoderOptions)options {
    @synchronized (_device) {
        rn_mtl4_require(recording && !recording->sealed && !encoderOpen,
                        @"Command buffer is not ready to start encoding");
        if (options != MTL4RenderEncoderOptionNone) return nil;
        rn_vk_visibility_policy visibilityPolicy = RN_VK_VISIBILITY_LEGACY;
        MTLRenderPassDescriptor *pass = rn_mtl4_render_pass(_device, descriptor, &visibilityPolicy);
        id<MTLRenderCommandEncoder> backing = pass ? [recording->commands renderCommandEncoderWithDescriptor:pass] : nil;
        if (!backing) return nil;
        RNRenderPass *renderPass = [(RedNaviMTLRenderCommandEncoder *)backing renderPass];
        renderPass->visibilityPolicy = visibilityPolicy;
        renderPass->supportsColorAttachmentMapping = descriptor.supportColorAttachmentMapping;
        encoderOpen = YES;
        return [[RNMetal4RenderEncoder alloc] initWithCommandBuffer:self backing:backing
            depthFormat:pass.depthAttachment.texture.pixelFormat stencilFormat:pass.stencilAttachment.texture.pixelFormat];
    }
}
@end

@interface RNMetal4CommitFeedback : NSObject <MTL4CommitFeedback>
@property (readonly, nullable) NSError *error;
@property (readonly) CFTimeInterval GPUStartTime;
@property (readonly) CFTimeInterval GPUEndTime;
- (instancetype)initWithError:(nullable NSError *)error startTime:(CFTimeInterval)start endTime:(CFTimeInterval)end;
@end

@implementation RNMetal4CommitFeedback
- (instancetype)initWithError:(nullable NSError *)error startTime:(CFTimeInterval)start endTime:(CFTimeInterval)end {
    if ((self = [super init])) {
        _error = error;
        _GPUStartTime = start;
        _GPUEndTime = end;
    }
    return self;
}
@end

@interface RNMetal4Queue : NSObject <MTL4CommandQueue>
@property (readonly) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label feedbackQueue:(nullable dispatch_queue_t)feedbackQueue;
@end

@implementation RNMetal4Queue {
    dispatch_queue_t _worker;
    dispatch_queue_t _feedbackQueue;
    NSMutableSet<RNMetal4ResidencySet *> *_residencySets;
    BOOL _failed; // Only touched by the queue worker.
    NSError *_failureError; // Only touched by the queue worker.
}
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label feedbackQueue:(nullable dispatch_queue_t)feedbackQueue {
    if ((self = [super init])) {
        _device = device;
        _label = [label copy];
        _feedbackQueue = feedbackQueue ?: dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
        _residencySets = [NSMutableSet new];
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            dispatch_queue_attr_make_with_autorelease_frequency(
                DISPATCH_QUEUE_SERIAL, DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM),
            QOS_CLASS_USER_INTERACTIVE, 0);
        _worker = dispatch_queue_create("org.rednavi.metal4.queue", attr);
    }
    return self;
}
- (void)execute:(RedNaviMTLCommandBuffer *)commands {
    if (_failed) {
        NSString *reason = _failureError.localizedDescription ?: @"Metal 4 queue aborted after an earlier command buffer error";
        [commands fail:reason];
        return;
    }
    // Keep the backend on its synchronous retirement path while this worker
    // provides asynchronous submission to callers of the Metal 4 queue.
    commands->completionHandlers = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    [commands commit];
    if (commands.status == MTLCommandBufferStatusError) {
        _failed = YES;
        _failureError = commands.error;
    }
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
        NSArray *queueSnapshots = rn_residency_snapshots(nil, _residencySets);
        for (RNMetal4CommandBuffer *buffer in buffers) {
            RNMetal4Recording *item = buffer->recording;
            item->commands->residencySnapshots = rn_residency_snapshots(queueSnapshots, item->residencySets);
            [item->residencySets removeAllObjects];
            [batch addObject:item];
            buffer->recording = nil;
        }
        dispatch_async(_worker, ^{
            for (RNMetal4Recording *item in batch) [self execute:item->commands];
            [batch removeAllObjects];
        });
    }
}
- (void)addResidencySet:(id<MTLResidencySet>)set {
    [self addResidencySets:&set count:1];
}
- (void)addResidencySets:(const id<MTLResidencySet> _Nonnull [_Nonnull])sets count:(NSUInteger)count {
    @synchronized (_device) {
        NSMutableSet<RNMetal4ResidencySet *> *combined = [_residencySets mutableCopy];
        for (NSUInteger i = 0; i < count; i++) [combined addObject:rn_mtl4_check_residency_set(_device, sets[i])];
        rn_mtl4_require(combined.count <= 32, @"Command queue supports at most 32 residency sets");
        _residencySets = combined;
    }
}
- (void)removeResidencySet:(id<MTLResidencySet>)set {
    [self removeResidencySets:&set count:1];
}
- (void)removeResidencySets:(const id<MTLResidencySet> _Nonnull [_Nonnull])sets count:(NSUInteger)count {
    @synchronized (_device) {
        for (NSUInteger i = 0; i < count; i++) [_residencySets removeObject:sets[i]];
    }
}
- (void)commit:(const id<MTL4CommandBuffer> _Nonnull [_Nonnull])commandBuffers count:(NSUInteger)count
       options:(MTL4CommitOptions *)options {
    if (!count) return;
    NSArray<MTL4CommitFeedbackHandler> *handlers = nil;
    if (options && [options respondsToSelector:@selector(feedbackHandlers)]) {
        handlers = [(id)options valueForKey:@"feedbackHandlers"];
    }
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
        NSArray *queueSnapshots = rn_residency_snapshots(nil, _residencySets);
        for (RNMetal4CommandBuffer *buffer in buffers) {
            RNMetal4Recording *item = buffer->recording;
            item->commands->residencySnapshots = rn_residency_snapshots(queueSnapshots, item->residencySets);
            [item->residencySets removeAllObjects];
            [batch addObject:item];
            buffer->recording = nil;
        }
        dispatch_async(_worker, ^{
            CFTimeInterval firstStart = 0.0, lastEnd = 0.0;
            NSError *firstError = nil;
            for (RNMetal4Recording *item in batch) {
                [self execute:item->commands];
                if (firstStart == 0.0) firstStart = item->commands.GPUStartTime;
                lastEnd = item->commands.GPUEndTime;
                if (!firstError && item->commands.error) firstError = item->commands.error;
            }
            [batch removeAllObjects];
            if (handlers.count) {
                RNMetal4CommitFeedback *fb = [[RNMetal4CommitFeedback alloc] initWithError:firstError
                                                                                 startTime:firstStart
                                                                                   endTime:lastEnd];
                dispatch_async(self->_feedbackQueue, ^{
                    for (MTL4CommitFeedbackHandler h in handlers) h(fb);
                });
            }
        });
    }
}
- (void)waitForDrawable:(id<MTLDrawable>)drawable {
    // Drawable acquisition is already synchronized before command recording on our serial queue.
    (void)drawable;
}
- (void)signalDrawable:(id<MTLDrawable>)drawable {
    if (!drawable) return;
    dispatch_async(_worker, ^{
        [drawable present];
    });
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

NS_ASSUME_NONNULL_END
#include "rn_mtl4_compiler.inc"
#if defined(RN_MTL_FSR314) && RN_MTL_FSR314
#include "../RedNaviFX/RNFSR314Bridge.inc"
#endif
NS_ASSUME_NONNULL_BEGIN

static BOOL rn_mtl4_enabled(NSError * _Nullable * _Nullable error) {
    if (rn_mtl4_requested() && rn_gate() && rn_vk_is_navi33(rn_vk_shared())) return YES;
    if (error) *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain
                                           code:MTLCommandBufferErrorInternal
                                       userInfo:@{NSLocalizedDescriptionKey:
                                           @"Experimental Metal 4 requires an admitted process and the Navi 33 RADV device"}];
    return NO;
}

static void rn_mtl4_install(Class cls) {
#if defined(RN_MTL_FSR314) && RN_MTL_FSR314
    RNFXRoutes modes = RNFXRequestedRoutes();
    if (modes) RNFXInstallRoutes(cls, modes, ^BOOL(id<MTLDevice> device) {
        (void)device;
        return rn_mtl4_enabled(NULL);
    });
    class_addMethod(cls, @selector(rn_fsr314TemporalScalerWithDescriptor:),
        imp_implementationWithBlock(^id(id device, MTLFXTemporalScalerDescriptor *descriptor) {
            return rn_mtl4_enabled(NULL) ? RNFXCreate314(device, descriptor) : nil;
        }), "@@:@");
    class_addMethod(cls, @selector(rn_fsr314FrameInterpolatorWithDescriptor:),
        imp_implementationWithBlock(^id(id device, MTLFXFrameInterpolatorDescriptor *descriptor) {
            return rn_mtl4_enabled(NULL) ? RNFXCreateInterpolation(device, descriptor) : nil;
        }), "@@:@");
#endif
    // The Objective-C new method family hands the caller a retained result.
    class_addMethod(cls, @selector(newMTL4CommandQueue), imp_implementationWithBlock(^uintptr_t(id device) {
        return rn_mtl4_enabled(NULL) ?
            (uintptr_t)CFBridgingRetain([[RNMetal4Queue alloc] initWithDevice:device label:nil feedbackQueue:nil]) : 0;
    }), "@@:");
    class_addMethod(cls, @selector(newMTL4CommandQueueWithDescriptor:error:),
                    imp_implementationWithBlock(^uintptr_t(id device, MTL4CommandQueueDescriptor *descriptor, NSError * _Nullable * _Nullable error) {
        if (!rn_mtl4_enabled(error)) return 0;
        return (uintptr_t)CFBridgingRetain([[RNMetal4Queue alloc] initWithDevice:device label:descriptor.label feedbackQueue:descriptor.feedbackQueue]);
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
    class_addMethod(cls, @selector(newArgumentTableWithDescriptor:error:),
                    imp_implementationWithBlock(^uintptr_t(id device, MTL4ArgumentTableDescriptor *descriptor, NSError * _Nullable * _Nullable error) {
        if (!rn_mtl4_enabled(error)) return 0;
        if (!descriptor || descriptor.maxBufferBindCount > RN_MTL_MAX_BUFFERS || descriptor.maxTextureBindCount > RN_MTL_MAX_TEXTURES ||
            descriptor.maxSamplerStateBindCount > RN_MTL_MAX_SAMPLERS) {
            rn_mtl4_library_error(error, @"The argument table requests unsupported binding counts");
            return 0;
        }
        rn_vk *vk = rn_vk_shared();
        if (descriptor.maxBufferBindCount && !rn_vk_supports_buffer_address(vk)) {
            rn_mtl4_library_error(error, @"RADV did not enable Vulkan buffer device addresses");
            return 0;
        }
        uint32_t maxStride = 0;
        if (descriptor.supportAttributeStrides) {
            maxStride = rn_vk_supports_dynamic_vstride(vk) ? rn_vk_max_vertex_stride(vk) : 0;
            if (!maxStride) {
                rn_mtl4_library_error(error, @"RADV did not enable dynamic vertex attribute strides");
                return 0;
            }
        }
        return (uintptr_t)CFBridgingRetain([[RNMetal4ArgumentTable alloc] initWithDevice:device
            bufferCount:descriptor.maxBufferBindCount textureCount:descriptor.maxTextureBindCount
            samplerCount:descriptor.maxSamplerStateBindCount maxAttributeStride:maxStride label:descriptor.label]);
    }), "@@:@^@");
    class_addMethod(cls, @selector(newTextureViewPoolWithDescriptor:error:),
                    imp_implementationWithBlock(^uintptr_t(id device, MTLResourceViewPoolDescriptor *descriptor, NSError * _Nullable * _Nullable error) {
        if (!rn_mtl4_enabled(error)) return 0;
        RNMetal4TextureViewPool *pool = [[RNMetal4TextureViewPool alloc] initWithDevice:device
            count:descriptor.resourceViewCount label:descriptor.label];
        if (!pool) rn_mtl4_library_error(error, @"Invalid texture view pool size");
        return pool ? (uintptr_t)CFBridgingRetain(pool) : 0;
    }), "@@:@^@");
    class_addMethod(cls, @selector(newCounterHeapWithDescriptor:error:),
                    imp_implementationWithBlock(^uintptr_t(id device, MTL4CounterHeapDescriptor *descriptor, NSError * _Nullable * _Nullable error) {
        if (!rn_mtl4_enabled(error)) return 0;
        const NSUInteger count = descriptor.count;
        if (descriptor.type != MTL4CounterHeapTypeTimestamp || !count || count > UINT32_MAX ||
            count > NSUIntegerMax / sizeof(MTL4TimestampHeapEntry)) {
            rn_mtl4_library_error(error, @"Unsupported counter heap type or entry count");
            return 0;
        }
        RedNaviMTLCounterSampleBuffer *samples = [[RedNaviMTLCounterSampleBuffer alloc]
            initWithDevice:device sampleCount:count label:nil error:error];
        if (!samples) return 0;
        RedNaviMTLBuffer *storage = [[RedNaviMTLBuffer alloc] initWithDevice:device
            length:count * sizeof(MTL4TimestampHeapEntry) options:MTLResourceStorageModeShared];
        if (!storage || ![storage contents]) {
            rn_mtl4_library_error(error, @"Counter heap storage allocation failed");
            return 0;
        }
        return (uintptr_t)CFBridgingRetain([[RNMetal4CounterHeap alloc] initWithSamples:samples storage:storage]);
    }), "@@:@^@");
    class_addMethod(cls, @selector(sizeOfCounterHeapEntry:),
                    imp_implementationWithBlock(^NSUInteger(id device, MTL4CounterHeapType type) {
        return rn_mtl4_enabled(NULL) && type == MTL4CounterHeapTypeTimestamp ? sizeof(MTL4TimestampHeapEntry) : 0;
    }), "Q@:q");
    class_addMethod(cls, @selector(queryTimestampFrequency), imp_implementationWithBlock(^uint64_t(id device) {
        if (!rn_mtl4_enabled(NULL)) return 0;
        rn_vk *vk = rn_vk_shared();
        const double period = rn_vk_timestamp_period(vk);
        return rn_vk_timestamp_valid_bits(vk) && period > 0 ? (uint64_t)(1e9 / period + 0.5) : 0;
    }), "Q@:");
    class_addMethod(cls, @selector(newCompilerWithDescriptor:error:),
                    imp_implementationWithBlock(^uintptr_t(id device, MTL4CompilerDescriptor *descriptor, NSError * _Nullable * _Nullable error) {
        if (!rn_mtl4_enabled(error)) return 0;
        if (descriptor.pipelineDataSetSerializer) {
            rn_mtl4_library_error(error, @"Pipeline data set serialization is unavailable");
            return 0;
        }
        return (uintptr_t)CFBridgingRetain([[RNMetal4Compiler alloc] initWithDevice:device label:descriptor.label]);
    }), "@@:@^@");
}

NS_ASSUME_NONNULL_END
