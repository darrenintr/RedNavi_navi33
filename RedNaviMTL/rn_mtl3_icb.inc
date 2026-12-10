// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

enum { RN_ICB_MAX_COMMANDS = 16384 };
static const MTLIndirectCommandType rn_icb_render_types =
    MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed |
    MTLIndirectCommandTypeDrawPatches | MTLIndirectCommandTypeDrawIndexedPatches |
    (MTLIndirectCommandType)(1u << 7) | (MTLIndirectCommandType)(1u << 8);
static const MTLIndirectCommandType rn_icb_compute_types =
    MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;

// 64-byte GPU-visible slot layout for GPU-written ICB commands (via Argument Buffers / BDA).
typedef struct RNICBGpuSlot {
    uint32_t commandType;       // 0 = empty, or MTLIndirectCommandType bit
    uint32_t primitive;         // MTLPrimitiveType
    uint32_t count;             // vertexCount / indexCount / patchCount
    uint32_t instances;         // instanceCount
    uint32_t start;             // vertexStart / patchStart
    int32_t  baseVertex;        // baseVertex
    uint32_t baseInstance;      // baseInstance
    uint32_t flags;             // bit 0 = index32, bit 1 = barrier
    uint32_t grid[3];           // compute/mesh grid (or patch control point count in grid[0])
    uint32_t local[3];          // compute/object threadgroup size
    uint32_t meshLocal[2];      // mesh local X/Y (Z defaults to 1)
} RNICBGpuSlot;
_Static_assert(sizeof(RNICBGpuSlot) == 64, "RNICBGpuSlot must be 64 bytes");

static BOOL rn_icb_range_fits(NSRange range, NSUInteger count) {
    return range.location <= count && range.length <= count - range.location;
}

typedef struct {
    MTLIndirectCommandType type;
    uint32_t primitive, start, count, instances, baseInstance;
    int32_t baseVertex;
    BOOL index32, barrier, hasRegion;
    NSUInteger indexOffset;
    MTLSize grid, local, meshLocal;
    MTLRegion region;
    uint32_t tgBytes[RN_MTL_MAX_THREADGROUP];
    uint32_t tgMask;
    uint32_t patchControlPoints;
    uint32_t tessFactorStride;
    uint64_t patchIndexOffset, ctrlPtIndexOffset, tessFactorOffset;
} RNICBCommandState;

@interface RNICBCommand : NSObject <NSCopying> {
@public
    RNICBCommandState state;
    id pipeline;
    RedNaviMTLBuffer *indices;
    RedNaviMTLBuffer *patchIndexBuf;
    RedNaviMTLBuffer *ctrlPtIndexBuf;
    RedNaviMTLBuffer *tessFactorBuf;
    uint32_t bufMask[4];
    uint32_t strideMask;
    RedNaviMTLBuffer *bufs[4][RN_MTL_SLOTS];
    uint64_t offs[4][RN_MTL_SLOTS];
    uint32_t strides[RN_MTL_SLOTS];
}
@end
@implementation RNICBCommand
- (id)copyWithZone:(NSZone * _Nullable)zone {
    RNICBCommand *copy = [[RNICBCommand allocWithZone:zone] init];
    copy->state = state;
    copy->pipeline = pipeline;
    copy->indices = indices;
    copy->patchIndexBuf = patchIndexBuf;
    copy->ctrlPtIndexBuf = ctrlPtIndexBuf;
    copy->tessFactorBuf = tessFactorBuf;
    copy->strideMask = strideMask;
    for (unsigned s = 0; s < 4; s++) {
        copy->bufMask[s] = bufMask[s];
        for (uint32_t m = bufMask[s]; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            copy->bufs[s][i] = bufs[s][i];
            copy->offs[s][i] = offs[s][i];
        }
    }
    for (uint32_t m = strideMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        copy->strides[i] = strides[i];
    }
    return copy;
}
@end

@interface RNICBSnapshot : NSObject {
@public
    uint64_t generation;
    NSRange range;
    NSArray<RNICBCommand *> *activeCommands;
}
@end
@implementation RNICBSnapshot
@end

@interface RedNaviMTLIndirectCommandBuffer : NSObject <MTLIndirectCommandBuffer> {
@public
    MTLIndirectCommandBufferDescriptor *descriptor;
    os_unfair_lock _lock;
    RNICBCommand * __strong *_slots;
    uint64_t *_activeBits;
    NSUInteger _activeWords;
    uint64_t _generation;
    RNICBSnapshot *_cachedSnapshot;
    MTLPurgeableState _purgeable;
    RedNaviMTLBuffer *_gpuRecordBuf;
    BOOL _gpuAddressExposed;
}
@property (readonly, nullable) id<MTLDevice> device;
@property (readonly) NSUInteger size;
@property (atomic, copy, nullable) NSString *label;
@property (readonly) MTLResourceOptions resourceOptions;
- (nullable instancetype)initWithDevice:(id<MTLDevice> _Nullable)dev descriptor:(MTLIndirectCommandBufferDescriptor *)desc
                          size:(NSUInteger)count options:(MTLResourceOptions)options;
- (NSArray *)snapshot:(NSRange)range;
- (RNICBSnapshot *)activeSnapshot:(NSRange)range;
- (void)replace:(NSRange)range commands:(NSArray *)commands;
@end

static inline RNICBCommand *rn_icb_slot_locked(RedNaviMTLIndirectCommandBuffer *buf, NSUInteger index) {
    RNICBCommand *cmd = buf->_slots[index];
    if (!cmd) {
        cmd = [RNICBCommand new];
        buf->_slots[index] = cmd;
    }
    buf->_generation++;
    buf->_cachedSnapshot = nil;
    return cmd;
}

static inline void rn_icb_mirror_gpu_slot_locked(RedNaviMTLIndirectCommandBuffer *buf, NSUInteger index, const RNICBCommandState *st) {
    if (!buf->_gpuRecordBuf || !buf->_gpuRecordBuf.contents || index >= buf.size) return;
    RNICBGpuSlot *slots = (RNICBGpuSlot *)buf->_gpuRecordBuf.contents;
    RNICBGpuSlot *g = &slots[index];
    memset(g, 0, sizeof(*g));
    if (!st || !st->type) return;
    g->commandType = (uint32_t)st->type;
    g->primitive = st->primitive;
    g->count = st->count;
    g->instances = st->instances;
    g->start = st->start;
    g->baseVertex = st->baseVertex;
    g->baseInstance = st->baseInstance;
    g->flags = (st->index32 ? 1u : 0u) | (st->barrier ? 2u : 0u);
    g->grid[0] = (uint32_t)(st->grid.width ? st->grid.width : st->patchControlPoints);
    g->grid[1] = (uint32_t)st->grid.height;
    g->grid[2] = (uint32_t)st->grid.depth;
    g->local[0] = (uint32_t)st->local.width;
    g->local[1] = (uint32_t)st->local.height;
    g->local[2] = (uint32_t)st->local.depth;
    g->meshLocal[0] = (uint32_t)st->meshLocal.width;
    g->meshLocal[1] = (uint32_t)st->meshLocal.height;
}

// Both pipeline states return BOOL; Metal 4 descriptors use the same selector for an enum.
@protocol RNICBPipelineState <NSObject>
@property (readonly) BOOL supportIndirectCommandBuffers;
@end

@interface RNICBEncoder : NSObject {
@protected
    RedNaviMTLIndirectCommandBuffer *_owner;
    NSUInteger _index;
}
- (instancetype)initWithBuffer:(RedNaviMTLIndirectCommandBuffer *)buffer index:(NSUInteger)index;
- (void)setPipeline:(id)pipeline expectedClass:(Class)cls;
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset stride:(NSUInteger)stride
           stage:(unsigned)stage index:(NSUInteger)index limit:(NSUInteger)limit;
@end

@implementation RNICBEncoder
- (instancetype)initWithBuffer:(RedNaviMTLIndirectCommandBuffer *)buffer index:(NSUInteger)index {
    if ((self = [super init])) { _owner = buffer; _index = index; }
    return self;
}
- (void)setPipeline:(id)pipeline expectedClass:(Class)cls {
    rn_mtl3_require(!_owner->descriptor.inheritPipelineState, @"ICB inherits its pipeline from the command encoder");
    rn_mtl3_require([pipeline isKindOfClass:cls] && [pipeline device] == _owner.device &&
                    [(id<RNICBPipelineState>)pipeline supportIndirectCommandBuffers], @"ICB pipeline must belong to this device and enable indirect commands");
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    cmd->pipeline = pipeline;
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset stride:(NSUInteger)stride
           stage:(unsigned)stage index:(NSUInteger)index limit:(NSUInteger)limit {
    rn_mtl3_require(!_owner->descriptor.inheritBuffers, @"ICB inherits its buffers from the command encoder");
    rn_mtl3_require(index < limit && index < RN_MTL_SLOTS, @"ICB binding index is outside the descriptor limit");
    rn_mtl3_require([buffer isKindOfClass:[RedNaviMTLBuffer class]] && buffer.device == _owner.device &&
                    offset <= buffer.length, @"Invalid ICB buffer or offset");
    RedNaviMTLBuffer *rb = (RedNaviMTLBuffer *)buffer;
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    cmd->bufMask[stage] |= 1u << index;
    cmd->bufs[stage][index] = rb;
    cmd->offs[stage][index] = offset;
    if (stage == 0) {
        if (stride) {
            cmd->strideMask |= 1u << index;
            cmd->strides[index] = (uint32_t)stride;
        } else {
            cmd->strideMask &= ~(1u << index);
            cmd->strides[index] = 0;
        }
    }
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)setBarrier {
    os_unfair_lock_lock(&_owner->_lock);
    rn_icb_slot_locked(_owner, _index)->state.barrier = YES;
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)clearBarrier {
    os_unfair_lock_lock(&_owner->_lock);
    rn_icb_slot_locked(_owner, _index)->state.barrier = NO;
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)reset { [_owner resetWithRange:NSMakeRange(_index, 1)]; }
@end

@interface RNICBRenderEncoder : RNICBEncoder
@end
@implementation RNICBRenderEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLIndirectRenderCommand)); }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline {
    [self setPipeline:pipeline expectedClass:[RedNaviMTLRenderPipelineState class]];
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setBuffer:buffer offset:offset stride:0 stage:0 index:index limit:_owner->descriptor.maxVertexBufferBindCount];
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    rn_mtl3_require(stride <= UINT32_MAX, @"ICB vertex stride exceeds 32 bits");
    if (@available(macOS 14.0, *))
        rn_mtl3_require(_owner->descriptor.supportDynamicAttributeStride, @"ICB descriptor must enable dynamic attribute strides");
    [self setBuffer:buffer offset:offset stride:stride stage:0 index:index limit:_owner->descriptor.maxVertexBufferBindCount];
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setBuffer:buffer offset:offset stride:0 stage:1 index:index limit:_owner->descriptor.maxFragmentBufferBindCount];
}
- (void)recordDraw:(RNICBCommandState)draw indices:(RedNaviMTLBuffer * _Nullable)indices {
    rn_mtl3_require((_owner->descriptor.commandTypes & draw.type) && draw.primitive <= MTLPrimitiveTypeTriangleStrip,
                    @"The ICB descriptor does not allow this draw");
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *existing = _owner->_slots[_index];
    if (existing && existing->state.type) {
        os_unfair_lock_unlock(&_owner->_lock);
        rn_mtl3_require(NO, @"Reset the ICB slot before recording another draw");
    }
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    const BOOL barrier = cmd->state.barrier;
    cmd->state = draw;
    cmd->state.barrier = barrier;
    cmd->indices = indices;
    if (cmd->state.type) _owner->_activeBits[_index >> 6] |= 1ull << (_index & 63u);
    else _owner->_activeBits[_index >> 6] &= ~(1ull << (_index & 63u));
    rn_icb_mirror_gpu_slot_locked(_owner, _index, &cmd->state);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount
   patchIndexBuffer:(id<MTLBuffer> _Nullable)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
      instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance
tessellationFactorBuffer:(id<MTLBuffer>)buffer tessellationFactorBufferOffset:(NSUInteger)offset
tessellationFactorBufferInstanceStride:(NSUInteger)instanceStride {
    rn_mtl3_require((_owner->descriptor.commandTypes & MTLIndirectCommandTypeDrawPatches) &&
                    patchStart <= UINT32_MAX && patchCount <= UINT32_MAX &&
                    instanceCount <= UINT32_MAX && baseInstance <= UINT32_MAX,
                    @"ICB drawPatches arguments are out of range");
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    const BOOL barrier = cmd->state.barrier;
    cmd->state = (RNICBCommandState){
        .type = MTLIndirectCommandTypeDrawPatches, .start = (uint32_t)patchStart, .count = (uint32_t)patchCount,
        .instances = (uint32_t)instanceCount, .baseInstance = (uint32_t)baseInstance, .barrier = barrier,
        .patchControlPoints = (uint32_t)numberOfPatchControlPoints, .tessFactorStride = (uint32_t)instanceStride,
        .patchIndexOffset = patchIndexBufferOffset, .tessFactorOffset = offset,
    };
    cmd->patchIndexBuf = [patchIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)patchIndexBuffer : nil;
    cmd->tessFactorBuf = [buffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)buffer : nil;
    _owner->_activeBits[_index >> 6] |= 1ull << (_index & 63u);
    rn_icb_mirror_gpu_slot_locked(_owner, _index, &cmd->state);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount
          patchIndexBuffer:(id<MTLBuffer> _Nullable)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset
             instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance
  tessellationFactorBuffer:(id<MTLBuffer>)buffer tessellationFactorBufferOffset:(NSUInteger)offset
tessellationFactorBufferInstanceStride:(NSUInteger)instanceStride {
    rn_mtl3_require((_owner->descriptor.commandTypes & MTLIndirectCommandTypeDrawIndexedPatches) &&
                    patchStart <= UINT32_MAX && patchCount <= UINT32_MAX &&
                    instanceCount <= UINT32_MAX && baseInstance <= UINT32_MAX,
                    @"ICB drawIndexedPatches arguments are out of range");
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    const BOOL barrier = cmd->state.barrier;
    cmd->state = (RNICBCommandState){
        .type = MTLIndirectCommandTypeDrawIndexedPatches, .start = (uint32_t)patchStart, .count = (uint32_t)patchCount,
        .instances = (uint32_t)instanceCount, .baseInstance = (uint32_t)baseInstance, .barrier = barrier,
        .patchControlPoints = (uint32_t)numberOfPatchControlPoints, .tessFactorStride = (uint32_t)instanceStride,
        .patchIndexOffset = patchIndexBufferOffset, .ctrlPtIndexOffset = controlPointIndexBufferOffset, .tessFactorOffset = offset,
    };
    cmd->patchIndexBuf = [patchIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)patchIndexBuffer : nil;
    cmd->ctrlPtIndexBuf = [controlPointIndexBuffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)controlPointIndexBuffer : nil;
    cmd->tessFactorBuf = [buffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)buffer : nil;
    _owner->_activeBits[_index >> 6] |= 1ull << (_index & 63u);
    rn_icb_mirror_gpu_slot_locked(_owner, _index, &cmd->state);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)setObjectBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    NSUInteger lim = RN_MTL_SLOTS;
    if (@available(macOS 14.0, *)) lim = _owner->descriptor.maxObjectBufferBindCount;
    [self setBuffer:buffer offset:offset stride:0 stage:2 index:index limit:lim];
}
- (void)setMeshBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    NSUInteger lim = RN_MTL_SLOTS;
    if (@available(macOS 14.0, *)) lim = _owner->descriptor.maxMeshBufferBindCount;
    [self setBuffer:buffer offset:offset stride:0 stage:3 index:index limit:lim];
}
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_THREADGROUP) return;
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    cmd->state.tgBytes[index] = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    if (length) cmd->state.tgMask |= 1u << index;
    else cmd->state.tgMask &= ~(1u << index);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)drawMeshThreadgroups:(MTLSize)threadgroupsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
   threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    const MTLIndirectCommandType mtype = (MTLIndirectCommandType)(1u << 7);
    rn_mtl3_require((_owner->descriptor.commandTypes & mtype) != 0, @"ICB descriptor does not allow drawMeshThreadgroups");
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    const BOOL barrier = cmd->state.barrier;
    const uint32_t tgMask = cmd->state.tgMask;
    uint32_t tgBytes[RN_MTL_MAX_THREADGROUP];
    memcpy(tgBytes, cmd->state.tgBytes, sizeof(tgBytes));
    cmd->state = (RNICBCommandState){
        .type = mtype, .barrier = barrier, .tgMask = tgMask,
        .grid = threadgroupsPerGrid, .local = threadsPerObjectThreadgroup, .meshLocal = threadsPerMeshThreadgroup,
    };
    memcpy(cmd->state.tgBytes, tgBytes, sizeof(tgBytes));
    _owner->_activeBits[_index >> 6] |= 1ull << (_index & 63u);
    rn_icb_mirror_gpu_slot_locked(_owner, _index, &cmd->state);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)drawMeshThreads:(MTLSize)threadsPerGrid threadsPerObjectThreadgroup:(MTLSize)threadsPerObjectThreadgroup
threadsPerMeshThreadgroup:(MTLSize)threadsPerMeshThreadgroup {
    const MTLIndirectCommandType mtype = (MTLIndirectCommandType)(1u << 8);
    rn_mtl3_require((_owner->descriptor.commandTypes & mtype) != 0, @"ICB descriptor does not allow drawMeshThreads");
    MTLSize objL = threadsPerObjectThreadgroup;
    MTLSize tg = {
        objL.width ? (threadsPerGrid.width + objL.width - 1) / objL.width : threadsPerGrid.width,
        objL.height ? (threadsPerGrid.height + objL.height - 1) / objL.height : threadsPerGrid.height,
        objL.depth ? (threadsPerGrid.depth + objL.depth - 1) / objL.depth : threadsPerGrid.depth,
    };
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    const BOOL barrier = cmd->state.barrier;
    const uint32_t tgMask = cmd->state.tgMask;
    uint32_t tgBytes[RN_MTL_MAX_THREADGROUP];
    memcpy(tgBytes, cmd->state.tgBytes, sizeof(tgBytes));
    cmd->state = (RNICBCommandState){
        .type = mtype, .barrier = barrier, .tgMask = tgMask,
        .grid = tg, .local = threadsPerObjectThreadgroup, .meshLocal = threadsPerMeshThreadgroup,
    };
    memcpy(cmd->state.tgBytes, tgBytes, sizeof(tgBytes));
    _owner->_activeBits[_index >> 6] |= 1ull << (_index & 63u);
    rn_icb_mirror_gpu_slot_locked(_owner, _index, &cmd->state);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    rn_mtl3_require(primitive <= MTLPrimitiveTypeTriangleStrip && start <= UINT32_MAX && count <= UINT32_MAX &&
                    instances <= UINT32_MAX && base <= UINT32_MAX, @"ICB draw arguments are out of range");
    [self recordDraw:(RNICBCommandState){.type = MTLIndirectCommandTypeDraw, .primitive = (uint32_t)primitive,
        .start = (uint32_t)start, .count = (uint32_t)count, .instances = (uint32_t)instances, .baseInstance = (uint32_t)base} indices:nil];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                 indexBuffer:(id<MTLBuffer>)buffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
                  baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)base {
    const size_t element = indexType == MTLIndexTypeUInt32 ? 4 : 2;
    rn_mtl3_require(primitive <= MTLPrimitiveTypeTriangleStrip && count <= UINT32_MAX && instances <= UINT32_MAX &&
                    base <= UINT32_MAX && baseVertex >= INT32_MIN && baseVertex <= INT32_MAX &&
                    (indexType == MTLIndexTypeUInt16 || indexType == MTLIndexTypeUInt32), @"ICB indexed draw arguments are out of range");
    rn_mtl3_require([buffer isKindOfClass:[RedNaviMTLBuffer class]] && buffer.device == _owner.device &&
                    !(offset % element) && offset <= buffer.length && count <= (buffer.length - offset) / element,
                    @"ICB indexed draw reads outside its index buffer");
    [self recordDraw:(RNICBCommandState){.type = MTLIndirectCommandTypeDrawIndexed, .primitive = (uint32_t)primitive,
        .count = (uint32_t)count, .instances = (uint32_t)instances, .baseInstance = (uint32_t)base,
        .index32 = indexType == MTLIndexTypeUInt32, .indexOffset = offset, .baseVertex = (int32_t)baseVertex}
             indices:(RedNaviMTLBuffer *)buffer];
}
@end

@interface RNICBComputeEncoder : RNICBEncoder
@end
@implementation RNICBComputeEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLIndirectComputeCommand)); }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline {
    [self setPipeline:pipeline expectedClass:[RedNaviMTLComputePipelineState class]];
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self setBuffer:buffer offset:offset stride:0 stage:0 index:index limit:_owner->descriptor.maxKernelBufferBindCount];
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index {
    rn_mtl3_require(!stride, @"ICB compute attribute strides require a translated stage input layout");
    [self setKernelBuffer:buffer offset:offset atIndex:index];
}
- (void)recordDispatch:(MTLIndirectCommandType)type grid:(MTLSize)grid local:(MTLSize)local {
    rn_mtl3_require((_owner->descriptor.commandTypes & type) && grid.width <= UINT32_MAX &&
                    grid.height <= UINT32_MAX && grid.depth <= UINT32_MAX &&
                    rn_threadgroup_fits(local, NSUIntegerMax), @"Invalid ICB compute command type or grid");
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *existing = _owner->_slots[_index];
    if (existing && existing->state.type) {
        os_unfair_lock_unlock(&_owner->_lock);
        rn_mtl3_require(NO, @"Reset the ICB slot before recording another dispatch");
    }
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    cmd->state.type = type; cmd->state.grid = grid; cmd->state.local = local;
    if (cmd->state.type) _owner->_activeBits[_index >> 6] |= 1ull << (_index & 63u);
    else _owner->_activeBits[_index >> 6] &= ~(1ull << (_index & 63u));
    rn_icb_mirror_gpu_slot_locked(_owner, _index, &cmd->state);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)concurrentDispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)local {
    [self recordDispatch:MTLIndirectCommandTypeConcurrentDispatch grid:groups local:local];
}
- (void)concurrentDispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)local {
    [self recordDispatch:MTLIndirectCommandTypeConcurrentDispatchThreads grid:threads local:local];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index {
    NSUInteger limit = RN_MTL_MAX_THREADGROUP;
    if (@available(macOS 14.0, *)) limit = _owner->descriptor.maxKernelThreadgroupMemoryBindCount;
    rn_mtl3_require(index < limit && index < RN_MTL_MAX_THREADGROUP && length <= UINT32_MAX,
                    @"Invalid ICB threadgroup memory index or size");
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    cmd->state.tgBytes[index] = (uint32_t)length;
    if (length) cmd->state.tgMask |= 1u << index;
    else cmd->state.tgMask &= ~(1u << index);
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)setStageInRegion:(MTLRegion)region {
    os_unfair_lock_lock(&_owner->_lock);
    RNICBCommand *cmd = rn_icb_slot_locked(_owner, _index);
    cmd->state.region = region;
    cmd->state.hasRegion = YES;
    os_unfair_lock_unlock(&_owner->_lock);
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height {
    rn_mtl3_require(!width && !height, @"ICB imageblock commands are unsupported");
}
@end

@implementation RedNaviMTLIndirectCommandBuffer
- (nullable instancetype)initWithDevice:(id<MTLDevice> _Nullable)dev descriptor:(MTLIndirectCommandBufferDescriptor *)desc
                          size:(NSUInteger)count options:(MTLResourceOptions)options {
    if (!desc || !count || count > RN_ICB_MAX_COMMANDS) return nil;
    const MTLIndirectCommandType types = desc.commandTypes;
    const BOOL render = types && !(types & ~rn_icb_render_types);
    const BOOL compute = types && !(types & ~rn_icb_compute_types);
    if ((!render && !compute) || desc.maxVertexBufferBindCount > RN_MTL_SLOTS ||
        desc.maxFragmentBufferBindCount > RN_MTL_SLOTS || desc.maxKernelBufferBindCount > RN_MTL_SLOTS ||
        (options & MTLResourceStorageModeMask) > MTLResourceStorageModePrivate ||
        (options & MTLResourceCPUCacheModeMask) > MTLResourceCPUCacheModeWriteCombined ||
        (options & MTLResourceHazardTrackingModeMask) > MTLResourceHazardTrackingModeTracked) return nil;
    if (@available(macOS 14.0, *))
        if (desc.maxKernelThreadgroupMemoryBindCount > RN_MTL_MAX_THREADGROUP ||
            (compute && desc.supportDynamicAttributeStride)) return nil;
    if ((self = [super init])) {
        _device = dev;
        _size = count;
        _resourceOptions = options;
        _purgeable = MTLPurgeableStateNonVolatile;
        _lock = OS_UNFAIR_LOCK_INIT;
        descriptor = [desc copy];
        _activeWords = (count + 63u) / 64u;
        _activeBits = calloc(_activeWords, sizeof(uint64_t));
        _slots = (RNICBCommand * __strong *)calloc(count, sizeof(RNICBCommand *));
        if (!_activeBits || !_slots) { free(_activeBits); free(_slots); _activeBits = NULL; _slots = NULL; return nil; }
        rn_vk *vk = rn_vk_shared();
        if (vk && dev) {
            _gpuRecordBuf = [[RedNaviMTLBuffer alloc] initWithDevice:dev
                                                              length:count * sizeof(RNICBGpuSlot)
                                                             options:MTLResourceStorageModeShared];
            if (_gpuRecordBuf && _gpuRecordBuf.contents)
                memset(_gpuRecordBuf.contents, 0, count * sizeof(RNICBGpuSlot));
        }
    }
    return self;
}
- (void)dealloc {
    if (_slots) {
        for (NSUInteger i = 0; i < _size; i++) _slots[i] = nil;
        free(_slots);
    }
    free(_activeBits);
}
- (MTLCPUCacheMode)cpuCacheMode { return (_resourceOptions & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift; }
- (MTLStorageMode)storageMode { return (_resourceOptions & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift; }
- (MTLHazardTrackingMode)hazardTrackingMode {
    return ((_resourceOptions & MTLResourceHazardTrackingModeMask) >> MTLResourceHazardTrackingModeShift) ?: MTLHazardTrackingModeTracked;
}
- (nullable id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _gpuRecordBuf ? _gpuRecordBuf.length : _size * sizeof(RNICBGpuSlot); }
- (MTLResourceID)gpuResourceID {
    os_unfair_lock_lock(&_lock);
    _gpuAddressExposed = YES;
    uint64_t addr = _gpuRecordBuf ? _gpuRecordBuf.gpuAddress : (uint64_t)(uintptr_t)self;
    os_unfair_lock_unlock(&_lock);
    return (MTLResourceID){addr};
}
- (BOOL)isAliasable { return NO; }
- (void)makeAliasable { rn_mtl3_require(NO, @"This ICB is not backed by a heap"); }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { (void)token; return KERN_NOT_SUPPORTED; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state {
    os_unfair_lock_lock(&_lock);
    const MTLPurgeableState previous = _purgeable;
    const BOOL empty = state == MTLPurgeableStateEmpty;
    if (state != MTLPurgeableStateKeepCurrent) _purgeable = state;
    os_unfair_lock_unlock(&_lock);
    if (empty) [self resetWithRange:NSMakeRange(0, _size)];
    return previous;
}
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)index {
    rn_mtl3_require(index < _size && (descriptor.commandTypes & rn_icb_render_types), @"Invalid ICB render slot");
    return (id)[[RNICBRenderEncoder alloc] initWithBuffer:self index:index];
}
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)index {
    rn_mtl3_require(index < _size && (descriptor.commandTypes & rn_icb_compute_types), @"Invalid ICB compute slot");
    return (id)[[RNICBComputeEncoder alloc] initWithBuffer:self index:index];
}
- (NSArray *)snapshot:(NSRange)range {
    os_unfair_lock_lock(&_lock);
    NSMutableArray *values = [[NSMutableArray alloc] initWithCapacity:range.length];
    NSNull *nullVal = [NSNull null];
    for (NSUInteger i = 0; i < range.length; i++) {
        RNICBCommand *value = _slots[range.location + i];
        [values addObject:value ? [value copy] : nullVal];
    }
    os_unfair_lock_unlock(&_lock);
    return values;
}
- (RNICBSnapshot *)activeSnapshot:(NSRange)range {
    os_unfair_lock_lock(&_lock);
    const BOOL canCache = !_gpuAddressExposed || !_gpuRecordBuf;
    if (canCache && _cachedSnapshot && _cachedSnapshot->generation == _generation &&
        NSEqualRanges(_cachedSnapshot->range, range)) {
        RNICBSnapshot *hit = _cachedSnapshot;
        os_unfair_lock_unlock(&_lock);
        return hit;
    }
    NSMutableArray<RNICBCommand *> *active = [NSMutableArray new];
    if (range.length) {
        const NSUInteger first = range.location, end = range.location + range.length;
        if (canCache) {
            const NSUInteger firstWord = first >> 6;
            const NSUInteger lastWord = (end - 1u) >> 6;
            for (NSUInteger wi = firstWord; wi <= lastWord && wi < _activeWords; wi++) {
                uint64_t word = _activeBits[wi];
                if (!word) continue;
                if (wi == firstWord && (first & 63u))
                    word &= (~0ull) << (first & 63u);
                if (wi == lastWord && (end & 63u))
                    word &= (1ull << (end & 63u)) - 1ull;
                while (word) {
                    const unsigned bit = (unsigned)__builtin_ctzll(word);
                    word &= word - 1ull;
                    const NSUInteger idx = (wi << 6) + bit;
                    RNICBCommand *value = _slots[idx];
                    if (value && value->state.type)
                        [active addObject:[value copy]];
                }
            }
        } else {
            const RNICBGpuSlot *gpuSlots = (_gpuRecordBuf && _gpuRecordBuf.contents) ? (const RNICBGpuSlot *)_gpuRecordBuf.contents : NULL;
            for (NSUInteger idx = first; idx < end; idx++) {
                RNICBCommand *value = _slots[idx];
                if (value && value->state.type) {
                    [active addObject:[value copy]];
                } else if (gpuSlots && gpuSlots[idx].commandType != 0) {
                    // Materialize GPU-written command slot from the BDA-backed ICB storage.
                    const RNICBGpuSlot *g = &gpuSlots[idx];
                    if ((descriptor.commandTypes & (MTLIndirectCommandType)g->commandType) != 0) {
                        RNICBCommand *mc = [RNICBCommand new];
                        mc->state.type = (MTLIndirectCommandType)g->commandType;
                        mc->state.primitive = g->primitive;
                        mc->state.count = g->count;
                        mc->state.instances = g->instances ? g->instances : 1u;
                        mc->state.start = g->start;
                        mc->state.baseVertex = g->baseVertex;
                        mc->state.baseInstance = g->baseInstance;
                        mc->state.index32 = (g->flags & 1u) != 0;
                        mc->state.barrier = (g->flags & 2u) != 0;
                        mc->state.grid = MTLSizeMake(g->grid[0], g->grid[1], g->grid[2]);
                        mc->state.local = MTLSizeMake(g->local[0], g->local[1], g->local[2]);
                        mc->state.meshLocal = MTLSizeMake(g->meshLocal[0], g->meshLocal[1], 1);
                        mc->state.patchControlPoints = g->grid[0];
                        [active addObject:mc];
                    }
                }
            }
        }
    }
    RNICBSnapshot *snap = [RNICBSnapshot new];
    snap->generation = _generation;
    snap->range = range;
    snap->activeCommands = active;
    if (canCache) _cachedSnapshot = snap;
    os_unfair_lock_unlock(&_lock);
    return snap;
}
- (void)replace:(NSRange)range commands:(NSArray *)commands {
    os_unfair_lock_lock(&_lock);
    NSNull *nullVal = [NSNull null];
    for (NSUInteger i = 0; i < range.length; i++) {
        const NSUInteger idx = range.location + i;
        id value = commands[i];
        if (value != nullVal) {
            RNICBCommand *cmd = value;
            _slots[idx] = cmd;
            if (cmd->state.type) _activeBits[idx >> 6] |= 1ull << (idx & 63u);
            else _activeBits[idx >> 6] &= ~(1ull << (idx & 63u));
            rn_icb_mirror_gpu_slot_locked(self, idx, &cmd->state);
        } else {
            _slots[idx] = nil;
            _activeBits[idx >> 6] &= ~(1ull << (idx & 63u));
            rn_icb_mirror_gpu_slot_locked(self, idx, NULL);
        }
    }
    _generation++;
    _cachedSnapshot = nil;
    os_unfair_lock_unlock(&_lock);
}
- (void)resetWithRange:(NSRange)range {
    rn_mtl3_require(rn_icb_range_fits(range, _size), @"ICB reset range is out of bounds");
    os_unfair_lock_lock(&_lock);
    if (range.location == 0 && range.length == _size) {
        for (NSUInteger i = 0; i < _size; i++) _slots[i] = nil;
        memset(_activeBits, 0, _activeWords * sizeof(uint64_t));
        if (_gpuRecordBuf && _gpuRecordBuf.contents)
            memset(_gpuRecordBuf.contents, 0, _size * sizeof(RNICBGpuSlot));
    } else {
        for (NSUInteger i = 0; i < range.length; i++) {
            const NSUInteger idx = range.location + i;
            _slots[idx] = nil;
            _activeBits[idx >> 6] &= ~(1ull << (idx & 63u));
            rn_icb_mirror_gpu_slot_locked(self, idx, NULL);
        }
    }
    _generation++;
    _cachedSnapshot = nil;
    os_unfair_lock_unlock(&_lock);
}
@end

@interface RNICBExecution : NSObject {
@public
    RedNaviMTLIndirectCommandBuffer *buffer;
    NSRange range;
    RNICBSnapshot *activeSnapshot;
}
- (RNICBSnapshot *)resolveActiveSnapshot;
@end
@implementation RNICBExecution
- (RNICBSnapshot *)resolveActiveSnapshot {
    if (!activeSnapshot) activeSnapshot = [buffer activeSnapshot:range];
    return activeSnapshot;
}
@end

@interface RNICBComputeBatch : NSObject {
@public
    RNICBExecution *execution;
    RNDispatch *tmpl;
}
@end
@implementation RNICBComputeBatch
@end

@interface RNICBBlit : NSObject {
@public
    RedNaviMTLIndirectCommandBuffer *source, *destination;
    NSRange range;
    NSUInteger destinationIndex;
}
- (void)run;
@end
@implementation RNICBBlit
- (void)run {
    if (source) {
        if (destination) {
            NSArray *snapshot = [source snapshot:range];
            [destination replace:NSMakeRange(destinationIndex, range.length) commands:snapshot];
        }
        // Optimization has no effect on the CPU representation.
    } else {
        [destination resetWithRange:range];
    }
}
@end

@interface RNICBRangeRead : NSObject {
@public
    RNICBExecution *execution;
    RedNaviMTLBuffer *rangeBuffer;
    NSUInteger offset;
}
- (NSString * _Nullable)readOnDevice:(rn_vk *)vk;
@end
@implementation RNICBRangeRead
- (NSString * _Nullable)readOnDevice:(rn_vk *)vk {
    if (!rangeBuffer->b || rangeBuffer->aliasable || rangeBuffer->userGone)
        return @"Indirect command range buffer is no longer available";
    if (rangeBuffer->userPtr && !rangeBuffer->userZeroCopy)
        [RedNaviMTLBuffer syncNoCopyIn:YES forBuffers:[NSSet setWithObject:rangeBuffer]];
    if (rangeBuffer->userGone) return @"Indirect command range buffer lost its caller memory";

    // The dependency boundary has retired preceding work. Copy through a
    // Vulkan staging buffer so even a private, GPU-written range is usable.
    rn_vk_buffer *scratch = rn_vk_upload_acquire(vk, sizeof(MTLIndirectCommandBufferExecutionRange));
    if (!scratch) return @"Could not allocate staging storage for an indirect command range";
    const int copied = rn_vk_buffer_copy(vk, rangeBuffer->b, offset, scratch, 0,
                                         sizeof(MTLIndirectCommandBufferExecutionRange));
    const void *bytes = copied ? rn_vk_buffer_contents(scratch) : NULL;
    if (!bytes) {
        rn_vk_buffer_destroy(vk, scratch);
        return @"Could not read the indirect command execution range";
    }
    MTLIndirectCommandBufferExecutionRange range;
    memcpy(&range, bytes, sizeof(range));
    rn_vk_upload_release(vk, scratch);
    const NSRange resolved = NSMakeRange(range.location, range.length);
    if (!rn_icb_range_fits(resolved, execution->buffer.size))
        return @"GPU selected an out-of-bounds indirect command range";
    execution->range = resolved;
    execution->activeSnapshot = nil;
    return nil;
}
@end

static RedNaviMTLIndirectCommandBuffer * _Nullable rn_icb_checked(RedNaviMTLCommandBuffer *cb, id object, NSRange range) {
    if (![object isKindOfClass:[RedNaviMTLIndirectCommandBuffer class]]) {
        [cb fail:@"Indirect commands require a RedNavi indirect command buffer"];
        return nil;
    }
    RedNaviMTLIndirectCommandBuffer *buffer = object;
    if (buffer.device != cb->dev || !rn_icb_range_fits(range, buffer.size)) {
        [cb fail:@"Indirect command buffer has the wrong device or an invalid range"];
        return nil;
    }
    return buffer;
}

static RNICBExecution * _Nullable rn_icb_execution(RedNaviMTLCommandBuffer *cb, id object, NSRange range, MTLIndirectCommandType types) {
    RedNaviMTLIndirectCommandBuffer *buffer = rn_icb_checked(cb, object, range);
    if (!buffer) return nil;
    if (!(buffer->descriptor.commandTypes & types)) {
        [cb fail:@"Indirect command buffer has the wrong command type for this encoder"];
        return nil;
    }
    if (!range.length) return nil;
    RNICBExecution *work = [RNICBExecution new];
    work->buffer = buffer;
    work->range = range;
    atomic_store_explicit(&cb->usesIndirectCommands, true, memory_order_relaxed);
    return work;
}

static RNICBRangeRead * _Nullable rn_icb_dynamic_range(RedNaviMTLCommandBuffer *cb, id object, id rangeObject,
                                             NSUInteger offset, MTLIndirectCommandType types) {
    RedNaviMTLIndirectCommandBuffer *buffer = rn_icb_checked(cb, object, NSMakeRange(0, 0));
    if (!buffer) return nil;
    if (![rangeObject isKindOfClass:[RedNaviMTLBuffer class]]) {
        [cb fail:@"Indirect command range requires a RedNavi buffer"];
        return nil;
    }
    RedNaviMTLBuffer *rangeBuffer = rangeObject;
    if (rangeBuffer->dev != cb->dev || offset % sizeof(uint32_t) || offset > rangeBuffer->len ||
        sizeof(MTLIndirectCommandBufferExecutionRange) > rangeBuffer->len - offset) {
        [cb fail:@"Indirect command range buffer has the wrong device, size, or alignment"];
        return nil;
    }
    RNICBExecution *work = rn_icb_execution(cb, buffer, NSMakeRange(0, buffer.size), types);
    if (!work) return nil;
    RNICBRangeRead *read = [RNICBRangeRead new];
    read->execution = work;
    read->rangeBuffer = rangeBuffer;
    read->offset = offset;
    return read;
}

static NSString * _Nullable rn_icb_apply_draw(RNRenderPass *pass, RNDraw *draw, RNICBCommand *command,
                                              MTLIndirectCommandBufferDescriptor *desc, id<MTLDevice> dev) {
    RedNaviMTLRenderPipelineState *pso = desc.inheritPipelineState ? draw->pso : command->pipeline;
    if (!pso || !pso->indirectCommands || pso->dev != dev)
        return @"Indirect draw requires a pipeline that enables indirect commands";
    if (command->indices && (!command->indices->b || command->indices->aliasable || command->indices->userGone))
        return @"Indirect draw uses an unavailable index buffer";
    draw->pso = pso;
    const RNICBCommandState *state = &command->state;
    draw->prim = state->primitive;
    draw->vertexStart = state->start;
    draw->vertexCount = state->count;
    draw->instanceCount = state->instances;
    draw->baseInstance = state->baseInstance;
    draw->baseVertex = state->baseVertex;
    draw->index32 = state->index32;
    draw->indexOffset = state->indexOffset;
    draw->indexBuf = command->indices;
    draw->barrierBefore |= state->barrier;
    if (state->type == MTLIndirectCommandTypeDrawPatches || state->type == MTLIndirectCommandTypeDrawIndexedPatches) {
        draw->isTess = YES;
        draw->patchIndexBuf = command->patchIndexBuf;
        draw->patchIndexOff = state->patchIndexOffset;
        draw->ctrlPtIndexBuf = command->ctrlPtIndexBuf;
        draw->ctrlPtIndexOff = state->ctrlPtIndexOffset;
        draw->tessFactorBuf = command->tessFactorBuf;
        draw->tessFactorOff = state->tessFactorOffset;
        draw->tessFactorStride = state->tessFactorStride;
    } else if (state->type == (MTLIndirectCommandType)(1u << 7) || state->type == (MTLIndirectCommandType)(1u << 8)) {
        draw->isMesh = YES;
        draw->meshGroups[0] = (uint32_t)state->grid.width;
        draw->meshGroups[1] = (uint32_t)state->grid.height;
        draw->meshGroups[2] = (uint32_t)state->grid.depth;
        draw->objLocal[0] = (uint32_t)(state->local.width ? state->local.width : 1);
        draw->objLocal[1] = (uint32_t)(state->local.height ? state->local.height : 1);
        draw->objLocal[2] = (uint32_t)(state->local.depth ? state->local.depth : 1);
        draw->meshLocal[0] = (uint32_t)(state->meshLocal.width ? state->meshLocal.width : 1);
        draw->meshLocal[1] = (uint32_t)(state->meshLocal.height ? state->meshLocal.height : 1);
        draw->meshLocal[2] = (uint32_t)(state->meshLocal.depth ? state->meshLocal.depth : 1);
        if (state->tgMask) {
            RNMeshStageState *ms = draw->meshState ? [draw->meshState snapshotCopy] : [RNMeshStageState new];
            for (uint32_t m = state->tgMask; m; m &= m - 1) {
                const unsigned idx = (unsigned)__builtin_ctz(m);
                if (idx < RN_MTL_MAX_THREADGROUP) ms->objTgLen[idx] = state->tgBytes[idx];
            }
            draw->meshState = ms;
            rn_pass_retain(pass, ms);
        }
    }
    if (desc.inheritBuffers) return nil;

    for (uint32_t m = draw->vstrideMask; m; m &= m - 1) draw->vstrides[__builtin_ctz(m)] = 0;
    draw->vstrideMask = 0;
    for (unsigned stage = 0; stage < 2; stage++) {
        for (uint32_t m = draw->bufMask[stage]; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            draw->bufs[stage][i] = nil;
            draw->offs[stage][i] = 0;
        }
        for (uint32_t m = draw->bytesMask[stage]; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            draw->bytesPtr[stage][i] = NULL;
            draw->bytesLen[stage][i] = 0;
        }
        draw->bufMask[stage] = draw->bytesMask[stage] = 0;
        for (uint32_t m = command->bufMask[stage]; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            RedNaviMTLBuffer *buf = command->bufs[stage][i];
            if (!buf || !buf->b || buf->aliasable || buf->userGone)
                return @"Indirect draw uses an unavailable buffer";
            draw->bufMask[stage] |= 1u << i;
            draw->bufs[stage][i] = buf;
            draw->offs[stage][i] = command->offs[stage][i];
            if (stage == 0 && (command->strideMask & (1u << i))) {
                const uint32_t stride = command->strides[i];
                if (!(pso->dynamicVstrideMask & (1u << i)) || stride < pso->minDynamicVstride[i])
                    return @"Indirect draw stride does not match its pipeline layout";
                draw->vstrideMask |= 1u << i;
                draw->vstrides[i] = stride;
            }
        }
    }
    if (draw->isMesh || command->bufMask[2] || command->bufMask[3]) {
        RNMeshStageState *ms = draw->meshState ? [draw->meshState snapshotCopy] : [RNMeshStageState new];
        for (unsigned slot = 0; slot < 2; slot++) {
            const unsigned stage = 2u + slot;
            for (uint32_t m = ms->bufMask[slot]; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                ms->bufs[slot][i] = nil;
                ms->offs[slot][i] = 0;
            }
            for (uint32_t m = ms->bytesMask[slot]; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                ms->bytesPtr[slot][i] = NULL;
                ms->bytesLen[slot][i] = 0;
            }
            ms->bufMask[slot] = ms->bytesMask[slot] = 0;
            for (uint32_t m = command->bufMask[stage]; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                RedNaviMTLBuffer *buf = command->bufs[stage][i];
                if (!buf || !buf->b || buf->aliasable || buf->userGone)
                    return @"Indirect mesh draw uses an unavailable buffer";
                ms->bufMask[slot] |= 1u << i;
                ms->bufs[slot][i] = buf;
                ms->offs[slot][i] = command->offs[stage][i];
            }
        }
        draw->meshState = ms;
        rn_pass_retain(pass, ms);
    }
    return nil;
}

static NSString * _Nullable rn_icb_expand_pass(RNRenderPass *pass) {
    if (!pass->hasICBDraws) return nil;
    uint32_t total = 0;
    for (uint32_t i = 0; i < pass->drawCount; i++) {
        if (pass->draws[i].icb) {
            RNICBSnapshot *snap = [pass->draws[i].icb resolveActiveSnapshot];
            rn_pass_retain(pass, snap);
            total += (uint32_t)snap->activeCommands.count;
        } else {
            total++;
        }
    }
    RNDraw *expanded = total ? malloc((size_t)total * sizeof(*expanded)) : NULL;
    if (total && !expanded) return @"Out of memory expanding indirect render commands";
    uint32_t out = 0;
    NSUInteger nextTs = 0;
    const NSUInteger tsCount = pass->timestamps.count;
    for (uint32_t i = 0; i < pass->drawCount; i++) {
        while (nextTs < tsCount && pass->timestamps[nextTs]->afterDraws == i)
            pass->timestamps[nextTs++]->afterDraws = out;
        const RNDraw tmpl = pass->draws[i];
        if (!tmpl.icb) {
            expanded[out++] = tmpl;
            continue;
        }
        RNICBExecution *work = tmpl.icb;
        RNICBSnapshot *snap = [work resolveActiveSnapshot];
        MTLIndirectCommandBufferDescriptor *desc = work->buffer->descriptor;
        id<MTLDevice> dev = work->buffer.device;
        BOOL first = YES;
        for (RNICBCommand *cmd in snap->activeCommands) {
            RNDraw *dst = &expanded[out++];
            *dst = tmpl;
            dst->icb = nil;
            dst->icbSlot = 0;
            dst->resolvedPipe = NULL;
            dst->stageBindGen[0] = dst->stageBindGen[1] = 0;
            dst->resourceGen = 0;
            dst->barrierBefore = first ? tmpl.barrierBefore : NO;
            first = NO;
            NSString *problem = rn_icb_apply_draw(pass, dst, cmd, desc, dev);
            if (problem) {
                free(expanded);
                return problem;
            }
        }
    }
    while (nextTs < tsCount) pass->timestamps[nextTs++]->afterDraws = out;
    free(pass->draws);
    pass->draws = expanded;
    pass->drawCount = out;
    pass->drawCap = total;
    pass->hasICBDraws = NO;
    pass->singlePsoValid = NO;
    pass->singlePso = nil;
    return nil;
}

static NSString * _Nullable rn_icb_expand_compute_batch(RNICBComputeBatch *batch, NSMutableArray *outRecords) {
    RNICBExecution *work = batch->execution;
    RNICBSnapshot *snap = [work resolveActiveSnapshot];
    MTLIndirectCommandBufferDescriptor *desc = work->buffer->descriptor;
    id<MTLDevice> dev = work->buffer.device;
    RNDispatch *tmpl = batch->tmpl;
    for (RNICBCommand *command in snap->activeCommands) {
        const RNICBCommandState *state = &command->state;
        RedNaviMTLComputePipelineState *pso = desc.inheritPipelineState ? tmpl->pso : command->pipeline;
        if (!pso || !pso->indirectCommands || pso->dev != dev)
            return @"Indirect dispatch requires a pipeline that enables indirect commands";
        const MTLSize local = state->local, grid = state->grid;
        if (!rn_threadgroup_fits(local, pso.maxTotalThreadsPerThreadgroup) ||
            !rn_matches_required_threadgroup(pso->requiredThreads_, local))
            return @"Indirect dispatch threadgroup shape does not match its pipeline";
        if (!grid.width || !grid.height || !grid.depth) continue;
        if (state->barrier) [outRecords addObject:[RNComputeBarrier new]];
        RNDispatch *dispatch = [RNDispatch new];
        dispatch->pso = pso;
        dispatch->hasMasks = YES;
        dispatch->concurrent = YES;
        dispatch->tpt = local;
        if (state->type == MTLIndirectCommandTypeConcurrentDispatch) {
            const uint64_t x = (uint64_t)grid.width * local.width, y = (uint64_t)grid.height * local.height, z = (uint64_t)grid.depth * local.depth;
            if (x > UINT32_MAX || y > UINT32_MAX || z > UINT32_MAX) return @"Indirect dispatch exceeds 32 bits per axis";
            dispatch->groups = grid;
            dispatch->threads = MTLSizeMake(x, y, z);
        } else {
            dispatch->groups = MTLSizeMake((grid.width + local.width - 1) / local.width,
                (grid.height + local.height - 1) / local.height, (grid.depth + local.depth - 1) / local.depth);
            dispatch->threads = grid;
        }
        dispatch->texMask = tmpl->texMask;
        for (uint64_t m = tmpl->texMask; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctzll(m);
            dispatch->texs[i] = tmpl->texs[i];
        }
        dispatch->sampMask = tmpl->sampMask;
        for (uint32_t m = tmpl->sampMask; m; m &= m - 1) {
            const unsigned i = (unsigned)__builtin_ctz(m);
            dispatch->samps[i] = tmpl->samps[i];
            dispatch->hasSampLod[i] = tmpl->hasSampLod[i];
            dispatch->sampLodMin[i] = tmpl->sampLodMin[i];
            dispatch->sampLodMax[i] = tmpl->sampLodMax[i];
        }
        dispatch->tgMask = state->tgMask;
        if (state->tgMask) memcpy(dispatch->tgBytes, state->tgBytes, sizeof(dispatch->tgBytes));
        if (state->hasRegion) { dispatch->stageInRegion = state->region; dispatch->hasStageInRegion = YES; }
        else { dispatch->stageInRegion = tmpl->stageInRegion; dispatch->hasStageInRegion = tmpl->hasStageInRegion; }
        if (desc.inheritBuffers) {
            dispatch->bufMask = tmpl->bufMask;
            for (uint32_t m = tmpl->bufMask; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                dispatch->bufs[i] = tmpl->bufs[i];
                dispatch->offs[i] = tmpl->offs[i];
            }
            dispatch->accelMask = tmpl->accelMask;
            for (uint32_t m = tmpl->accelMask; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                dispatch->accels[i] = tmpl->accels[i];
            }
            dispatch->bytesMask = tmpl->bytesMask;
            dispatch->bytesOwner = tmpl->bytesOwner;
            for (uint32_t m = tmpl->bytesMask; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                dispatch->bytesPtr[i] = tmpl->bytesPtr[i];
                dispatch->bytesLen[i] = tmpl->bytesLen[i];
            }
            dispatch->pushLen = tmpl->pushLen;
            if (tmpl->pushLen) memcpy(dispatch->push, tmpl->push, tmpl->pushLen);
        } else {
            dispatch->pushLen = 0;
            dispatch->bufMask = 0;
            dispatch->bytesMask = 0;
            for (uint32_t m = command->bufMask[0]; m; m &= m - 1) {
                const unsigned i = (unsigned)__builtin_ctz(m);
                RedNaviMTLBuffer *buf = command->bufs[0][i];
                if (!buf || !buf->b || buf->aliasable || buf->userGone)
                    return @"Indirect dispatch uses an unavailable buffer";
                dispatch->bufMask |= 1u << i;
                dispatch->bufs[i] = buf;
                dispatch->offs[i] = command->offs[0][i];
            }
        }
        [outRecords addObject:dispatch];
    }
    return nil;
}

NS_ASSUME_NONNULL_END
