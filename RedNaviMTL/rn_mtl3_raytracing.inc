// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 2/3 Hardware Ray Tracing:
// - RedNaviMTLAccelerationStructure (<MTLAccelerationStructure>)
// - RedNaviMTLIntersectionFunctionTable (<MTLIntersectionFunctionTable>)
// - RNAccelOp + RedNaviMTLAccelerationStructureCommandEncoder (<MTLAccelerationStructureCommandEncoder>)

@interface RedNaviMTLAccelerationStructure : NSObject <MTLAccelerationStructure> {
@public
    id<MTLDevice> dev;
    NSString *label_;
    rn_vk_accel_struct *as;
    uint64_t desiredSize;
    int kindFlag; // 0 = BLAS, 1 = TLAS, 2 = GENERIC
    BOOL aliasable;
    os_unfair_lock lock;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d size:(NSUInteger)size kind:(int)kind;
- (rn_vk_accel_struct *)ensureCreatedForKind:(int)kind;
@end

@implementation RedNaviMTLAccelerationStructure
+ (void)load {
    class_addProtocol(self, @protocol(MTLAccelerationStructure));
    class_addProtocol(self, @protocol(MTLResource));
}
- (instancetype)initWithDevice:(id<MTLDevice>)d size:(NSUInteger)size kind:(int)kind {
    if (!size) return nil;
    if (!(self = [super init])) return nil;
    dev = d;
    desiredSize = (uint64_t)size;
    kindFlag = kind;
    lock = OS_UNFAIR_LOCK_INIT;
    rn_vk *vk = rn_vk_shared();
    if (vk) {
        if (!rn_vk_supports_ray_tracing(vk)) return nil;
        as = rn_vk_accel_create(vk, desiredSize, kindFlag);
        if (!as) return nil;
    }
    return self;
}
- (void)dealloc {
    if (as) {
        rn_vk *vk = rn_vk_shared();
        if (vk) rn_vk_accel_destroy(vk, as);
        as = NULL;
    }
}
- (rn_vk_accel_struct *)ensureCreatedForKind:(int)kind {
    os_unfair_lock_lock(&lock);
    if (!as) {
        rn_vk *vk = rn_vk_shared();
        if (vk && rn_vk_supports_ray_tracing(vk)) {
            kindFlag = kind;
            as = rn_vk_accel_create(vk, desiredSize, kind);
        }
    }
    rn_vk_accel_struct *res = as;
    os_unfair_lock_unlock(&lock);
    return res;
}
- (NSUInteger)size {
    return as ? (NSUInteger)rn_vk_accel_size(as) : (NSUInteger)desiredSize;
}
- (MTLResourceID)gpuResourceID {
    uint64_t addr = as ? rn_vk_accel_gpu_address(as) : (uint64_t)(uintptr_t)self;
    MTLResourceID r = { addr };
    return r;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return [self size]; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable { aliasable = YES; }
- (BOOL)isAliasable { return aliasable; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { (void)token; return 0; }
@end

static rn_vk_accel_struct *rn_accel_vk_handle(id obj) {
    if (![obj isKindOfClass:[RedNaviMTLAccelerationStructure class]]) return NULL;
    return ((RedNaviMTLAccelerationStructure *)obj)->as;
}

@interface RedNaviMTLIntersectionFunctionTable : NSObject <MTLIntersectionFunctionTable> {
@public
    id<MTLDevice> dev;
    NSString *label_;
    NSUInteger functionCount;
    RedNaviMTLBuffer *backingBuffer;
    NSMutableData *hostWords;
    uint32_t heapTableId;
    RedNaviMTLBuffer *attachedBufs[RN_MTL_MAX_BUFFERS];
    uint64_t attachedOffs[RN_MTL_MAX_BUFFERS];
    os_unfair_lock lock;
    BOOL aliasable;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d functionCount:(NSUInteger)count;
- (const uint32_t *)tableWords;
- (NSUInteger)tableWordCount;
@end

@implementation RedNaviMTLIntersectionFunctionTable
+ (void)load {
    class_addProtocol(self, @protocol(MTLIntersectionFunctionTable));
    class_addProtocol(self, @protocol(MTLResource));
}
- (instancetype)initWithDevice:(id<MTLDevice>)d functionCount:(NSUInteger)count {
    if (count > (UINT32_MAX - 2u) / 4u) return nil;
    if (!(self = [super init])) return nil;
    dev = d;
    functionCount = count;
    lock = OS_UNFAIR_LOCK_INIT;
    const NSUInteger wordCount = 2 + count + RN_MTL_MAX_BUFFERS * 2u;
    NSUInteger byteLen = wordCount * sizeof(uint32_t);
    if (byteLen < 16) byteLen = 16;
    rn_vk *vk = rn_vk_shared();
    if (vk) {
        backingBuffer = [[RedNaviMTLBuffer alloc] initWithDevice:d length:byteLen options:MTLResourceStorageModeShared];
        if (!backingBuffer) return nil;
        uint32_t *w = (uint32_t *)backingBuffer.contents;
        if (w) {
            memset(w, 0, byteLen);
            w[0] = 1u;
            w[1] = (uint32_t)count;
        }
        heapTableId = rn_vk_heap_register_func_table(vk, backingBuffer->b);
    } else {
        hostWords = [NSMutableData dataWithLength:byteLen];
        uint32_t *w = (uint32_t *)hostWords.mutableBytes;
        if (w) {
            w[0] = 1u;
            w[1] = (uint32_t)count;
        }
    }
    return self;
}
- (void)dealloc {
    if (heapTableId) {
        rn_vk *vk = rn_vk_shared();
        if (vk) rn_vk_heap_unregister_func_table(vk, heapTableId);
        heapTableId = 0;
    }
}
- (const uint32_t *)tableWords {
    if (backingBuffer) return (const uint32_t *)backingBuffer.contents;
    return (const uint32_t *)hostWords.bytes;
}
- (NSUInteger)tableWordCount { return 2 + functionCount; }
- (void)setRawWord:(uint32_t)word atIndex:(NSUInteger)index {
    if (index >= functionCount) return;
    os_unfair_lock_lock(&lock);
    uint32_t *w = backingBuffer ? (uint32_t *)backingBuffer.contents : (uint32_t *)hostWords.mutableBytes;
    if (w) w[2 + index] = word;
    os_unfair_lock_unlock(&lock);
}
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
    uint32_t word = 0;
    if ([function isKindOfClass:[RedNaviMTLFunctionHandle class]])
        word = ((RedNaviMTLFunctionHandle *)function)->handleWord;
    [self setRawWord:word atIndex:index];
}
- (void)setFunctions:(const id<MTLFunctionHandle> __unsafe_unretained [])functions withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFunction:(functions ? functions[i] : nil) atIndex:range.location + i];
}
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature atIndex:(NSUInteger)index {
    (void)signature;
    // Reserved opaque triangle intersection handle word (FunctionHandle::RESERVED_WORD = 1)
    [self setRawWord:1u atIndex:index];
}
- (void)setOpaqueTriangleIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setOpaqueTriangleIntersectionFunctionWithSignature:signature atIndex:range.location + i];
}
- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature atIndex:(NSUInteger)index {
    (void)signature;
    [self setRawWord:1u atIndex:index];
}
- (void)setOpaqueCurveIntersectionFunctionWithSignature:(MTLIntersectionFunctionSignature)signature withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setOpaqueCurveIntersectionFunctionWithSignature:signature atIndex:range.location + i];
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_BUFFERS) return;
    os_unfair_lock_lock(&lock);
    RedNaviMTLBuffer *rb = [buffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)buffer : nil;
    attachedBufs[index] = rb;
    attachedOffs[index] = offset;
    uint64_t addr = 0;
    if (rb && rb->b) {
        const uint64_t base = rn_vk_buffer_address(rb->b);
        if (base && offset <= rb->len) addr = base + (uint64_t)offset;
    }
    uint32_t *w = backingBuffer ? (uint32_t *)backingBuffer.contents : (uint32_t *)hostWords.mutableBytes;
    if (w) {
        const NSUInteger baseWord = 2 + functionCount + index * 2u;
        w[baseWord] = (uint32_t)(addr & 0xffffffffull);
        w[baseWord + 1u] = (uint32_t)(addr >> 32);
    }
    os_unfair_lock_unlock(&lock);
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:(buffers ? buffers[i] : nil) offset:(offsets ? offsets[i] : 0) atIndex:range.location + i];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)functionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [functionTable isKindOfClass:[RedNaviMTLVisibleFunctionTable class]]
        ? ((RedNaviMTLVisibleFunctionTable *)functionTable)->backingBuffer : nil;
    [self setBuffer:buf offset:0 atIndex:bufferIndex];
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])functionTables withBufferRange:(NSRange)bufferRange {
    for (NSUInteger i = 0; i < bufferRange.length; i++)
        [self setVisibleFunctionTable:(functionTables ? functionTables[i] : nil) atBufferIndex:bufferRange.location + i];
}
- (MTLResourceID)gpuResourceID {
    MTLResourceID r = { (uint64_t)heapTableId };
    return r;
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModeShared; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeDefault; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModeShared; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return backingBuffer ? backingBuffer.length : hostWords.length; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)makeAliasable { aliasable = YES; }
- (BOOL)isAliasable { return aliasable; }
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)token { (void)token; return 0; }
@end

// Translate an MTLAccelerationStructureDescriptor into rn_vk_accel_build_desc.
// Caller must free *outGeoms and *outBlasAddrs.
static BOOL rn_mtl_translate_accel_desc(MTLAccelerationStructureDescriptor *desc, BOOL forBuild,
                                        rn_vk_accel_build_desc *outDesc,
                                        rn_vk_accel_geom **outGeoms, uint64_t **outBlasAddrs,
                                        uint64_t *outTotalPrims) {
    memset(outDesc, 0, sizeof(*outDesc));
    *outGeoms = NULL;
    *outBlasAddrs = NULL;
    if (outTotalPrims) *outTotalPrims = 0;
    if (!desc) return NO;
    outDesc->flags = (uint32_t)desc.usage;
    if ([desc isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
        MTLPrimitiveAccelerationStructureDescriptor *pd = (MTLPrimitiveAccelerationStructureDescriptor *)desc;
        NSArray<MTLAccelerationStructureGeometryDescriptor *> *gds = pd.geometryDescriptors;
        if (!gds.count) return NO;
        rn_vk_accel_geom *geoms = calloc(gds.count, sizeof(*geoms));
        if (!geoms) return NO;
        uint64_t total = 0;
        for (NSUInteger i = 0; i < gds.count; i++) {
            MTLAccelerationStructureGeometryDescriptor *gd = gds[i];
            rn_vk_accel_geom *g = &geoms[i];
            g->opaque = gd.opaque ? 1u : 0u;
            g->no_dup_anyhit = gd.allowDuplicateIntersectionFunctionInvocation ? 0u : 1u;
            if ([gd isKindOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
                MTLAccelerationStructureTriangleGeometryDescriptor *td = (MTLAccelerationStructureTriangleGeometryDescriptor *)gd;
                g->kind = 0;
                g->prim_count = (uint32_t)td.triangleCount;
                g->vertex_stride = (uint32_t)(td.vertexStride ? td.vertexStride : 12u);
                g->vertex_format = 30u; // MTLAttributeFormatFloat3
                if (@available(macOS 13.0, *)) {
                    if ([td respondsToSelector:@selector(vertexFormat)] && td.vertexFormat != MTLAttributeFormatInvalid)
                        g->vertex_format = (uint32_t)td.vertexFormat;
                }
                if ([td.vertexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                    RedNaviMTLBuffer *vb = (RedNaviMTLBuffer *)td.vertexBuffer;
                    g->vertex_buf = vb->b;
                    g->vertex_offset = td.vertexBufferOffset;
                    if (vb->len > td.vertexBufferOffset && g->vertex_stride)
                        g->max_vertex = (uint32_t)((vb->len - td.vertexBufferOffset) / g->vertex_stride);
                }
                if (td.indexBuffer && [td.indexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                    g->index_buf = ((RedNaviMTLBuffer *)td.indexBuffer)->b;
                    g->index_offset = td.indexBufferOffset;
                    g->index_type = td.indexType == MTLIndexTypeUInt32 ? 1u : 2u;
                }
                if (@available(macOS 13.0, *)) {
                    if ([td respondsToSelector:@selector(transformationMatrixBuffer)] &&
                        [td.transformationMatrixBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                        g->transform_buf = ((RedNaviMTLBuffer *)td.transformationMatrixBuffer)->b;
                        g->transform_offset = td.transformationMatrixBufferOffset;
                    }
                }
                total += g->prim_count;
            } else if ([gd isKindOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
                MTLAccelerationStructureBoundingBoxGeometryDescriptor *bd = (MTLAccelerationStructureBoundingBoxGeometryDescriptor *)gd;
                g->kind = 1;
                g->prim_count = (uint32_t)bd.boundingBoxCount;
                g->vertex_stride = (uint32_t)(bd.boundingBoxStride ? bd.boundingBoxStride : 24u);
                if ([bd.boundingBoxBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                    g->vertex_buf = ((RedNaviMTLBuffer *)bd.boundingBoxBuffer)->b;
                    g->vertex_offset = bd.boundingBoxBufferOffset;
                }
                total += g->prim_count;
            } else if ([gd isKindOfClass:[MTLAccelerationStructureMotionTriangleGeometryDescriptor class]]) {
                MTLAccelerationStructureMotionTriangleGeometryDescriptor *md = (MTLAccelerationStructureMotionTriangleGeometryDescriptor *)gd;
                g->kind = 0;
                g->prim_count = (uint32_t)md.triangleCount;
                g->vertex_stride = (uint32_t)(md.vertexStride ? md.vertexStride : 12u);
                g->vertex_format = 30u;
                MTLMotionKeyframeData *kf = md.vertexBuffers.firstObject;
                if (kf && [kf.buffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                    RedNaviMTLBuffer *vb = (RedNaviMTLBuffer *)kf.buffer;
                    g->vertex_buf = vb->b;
                    g->vertex_offset = kf.offset;
                    if (vb->len > kf.offset && g->vertex_stride)
                        g->max_vertex = (uint32_t)((vb->len - kf.offset) / g->vertex_stride);
                }
                if (md.indexBuffer && [md.indexBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                    g->index_buf = ((RedNaviMTLBuffer *)md.indexBuffer)->b;
                    g->index_offset = md.indexBufferOffset;
                    g->index_type = md.indexType == MTLIndexTypeUInt32 ? 1u : 2u;
                }
                total += g->prim_count;
            } else if ([gd isKindOfClass:[MTLAccelerationStructureMotionBoundingBoxGeometryDescriptor class]]) {
                MTLAccelerationStructureMotionBoundingBoxGeometryDescriptor *mb = (MTLAccelerationStructureMotionBoundingBoxGeometryDescriptor *)gd;
                g->kind = 1;
                g->prim_count = (uint32_t)mb.boundingBoxCount;
                g->vertex_stride = (uint32_t)(mb.boundingBoxStride ? mb.boundingBoxStride : 24u);
                MTLMotionKeyframeData *kf = mb.boundingBoxBuffers.firstObject;
                if (kf && [kf.buffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                    g->vertex_buf = ((RedNaviMTLBuffer *)kf.buffer)->b;
                    g->vertex_offset = kf.offset;
                }
                total += g->prim_count;
            } else {
                free(geoms);
                return NO;
            }
        }
        outDesc->is_tlas = 0;
        outDesc->ngeoms = (uint32_t)gds.count;
        outDesc->geoms = geoms;
        *outGeoms = geoms;
        if (outTotalPrims) *outTotalPrims = total;
        return YES;
    }
    if ([desc isKindOfClass:[MTLInstanceAccelerationStructureDescriptor class]]) {
        MTLInstanceAccelerationStructureDescriptor *idsc = (MTLInstanceAccelerationStructureDescriptor *)desc;
        rn_vk_accel_geom *g = calloc(1, sizeof(*g));
        if (!g) return NO;
        g->kind = 2;
        g->prim_count = (uint32_t)idsc.instanceCount;
        g->instance_stride = (uint32_t)idsc.instanceDescriptorStride;
        g->instance_offset = idsc.instanceDescriptorBufferOffset;
        if ([idsc.instanceDescriptorBuffer isKindOfClass:[RedNaviMTLBuffer class]])
            g->instance_buf = ((RedNaviMTLBuffer *)idsc.instanceDescriptorBuffer)->b;
        if (@available(macOS 12.0, *)) {
            if (idsc.instanceDescriptorType == MTLAccelerationStructureInstanceDescriptorTypeUserID)
                g->instance_has_user_id = 1;
        }
        NSArray<id<MTLAccelerationStructure>> *insts = idsc.instancedAccelerationStructures;
        if (insts.count) {
            uint64_t *addrs = calloc(insts.count, sizeof(uint64_t));
            if (!addrs) { free(g); return NO; }
            for (NSUInteger i = 0; i < insts.count; i++) {
                id<MTLAccelerationStructure> blas = insts[i];
                if ([blas isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
                    RedNaviMTLAccelerationStructure *ra = (RedNaviMTLAccelerationStructure *)blas;
                    addrs[i] = ra->as ? rn_vk_accel_gpu_address(ra->as) : 0;
                }
            }
            g->blas_addrs = addrs;
            g->nblas_addrs = (uint32_t)insts.count;
            *outBlasAddrs = addrs;
        }
        outDesc->is_tlas = 1;
        outDesc->ngeoms = 1;
        outDesc->geoms = g;
        *outGeoms = g;
        if (outTotalPrims) *outTotalPrims = g->prim_count;
        return YES;
    }
    if (@available(macOS 14.0, *)) {
        if ([desc isKindOfClass:[MTLIndirectInstanceAccelerationStructureDescriptor class]]) {
            MTLIndirectInstanceAccelerationStructureDescriptor *iid = (MTLIndirectInstanceAccelerationStructureDescriptor *)desc;
            rn_vk_accel_geom *g = calloc(1, sizeof(*g));
            if (!g) return NO;
            g->kind = 2;
            uint32_t count = (uint32_t)iid.maxInstanceCount;
            if (forBuild && [iid.instanceCountBuffer isKindOfClass:[RedNaviMTLBuffer class]]) {
                RedNaviMTLBuffer *cbuf = (RedNaviMTLBuffer *)iid.instanceCountBuffer;
                const uint8_t *p = cbuf->b ? rn_vk_buffer_contents(cbuf->b) : NULL;
                if (p && iid.instanceCountBufferOffset + 4u <= cbuf->len) {
                    uint32_t gpuCount = 0;
                    memcpy(&gpuCount, p + iid.instanceCountBufferOffset, 4);
                    if (gpuCount <= count) count = gpuCount;
                }
            }
            g->prim_count = count;
            g->instance_stride = (uint32_t)(iid.instanceDescriptorStride ? iid.instanceDescriptorStride : 72u);
            g->instance_offset = iid.instanceDescriptorBufferOffset;
            g->instance_has_user_id = 2; // indirect descriptor with inline 64-bit accelerationStructureID
            if ([iid.instanceDescriptorBuffer isKindOfClass:[RedNaviMTLBuffer class]])
                g->instance_buf = ((RedNaviMTLBuffer *)iid.instanceDescriptorBuffer)->b;
            outDesc->is_tlas = 1;
            outDesc->ngeoms = 1;
            outDesc->geoms = g;
            *outGeoms = g;
            if (outTotalPrims) *outTotalPrims = count;
            return YES;
        }
    }
    return NO;
}

static MTLAccelerationStructureSizes rn_mtl_accel_sizes_for_desc(MTLAccelerationStructureDescriptor *desc) {
    MTLAccelerationStructureSizes out = {0, 0, 0};
    rn_vk_accel_build_desc vkDesc;
    rn_vk_accel_geom *geoms = NULL;
    uint64_t *blasAddrs = NULL;
    uint64_t totalPrims = 0;
    if (!rn_mtl_translate_accel_desc(desc, NO, &vkDesc, &geoms, &blasAddrs, &totalPrims))
        return out;
    rn_vk *vk = rn_vk_shared();
    if (vk && rn_vk_supports_ray_tracing(vk)) {
        rn_vk_accel_sizes sz = {0};
        if (rn_vk_accel_get_sizes(vk, &vkDesc, &sz) == 0) {
            out.accelerationStructureSize = (NSUInteger)sz.accel_size;
            out.buildScratchBufferSize = (NSUInteger)sz.build_scratch_size;
            out.refitScratchBufferSize = (NSUInteger)sz.refit_scratch_size;
        }
    } else if (!vk) {
        // Host unit test fallback without a live Vulkan device.
        const NSUInteger base = 256u + (NSUInteger)(totalPrims * 64u);
        out.accelerationStructureSize = (base + 255u) & ~255u;
        out.buildScratchBufferSize = (256u + (NSUInteger)(totalPrims * 32u) + 255u) & ~255u;
        out.refitScratchBufferSize = out.buildScratchBufferSize;
    }
    free(geoms);
    free(blasAddrs);
    return out;
}

typedef enum {
    RN_ACCEL_OP_BUILD = 0,
    RN_ACCEL_OP_REFIT = 1,
    RN_ACCEL_OP_COPY = 2,
    RN_ACCEL_OP_COMPACT = 3,
    RN_ACCEL_OP_WRITE_COMPACTED_SIZE = 4,
} RNAccelOpKind;

@interface RNAccelOp : NSObject {
@public
    RNAccelOpKind kind;
    RedNaviMTLAccelerationStructure *dst;
    RedNaviMTLAccelerationStructure *src;
    MTLAccelerationStructureDescriptor *desc;
    RedNaviMTLBuffer *scratch;
    uint64_t scratchOffset;
    RedNaviMTLBuffer *sizeBuf;
    uint64_t sizeOffset;
    BOOL size32;
}
- (NSString *)encodeIntoBatch:(rn_vk_accel_batch *)batch device:(rn_vk *)vk;
- (NSString *)runOnDevice:(rn_vk *)vk;
@end

@implementation RNAccelOp
- (NSString *)encodeIntoBatch:(rn_vk_accel_batch *)batch device:(rn_vk *)vk {
    if (!batch || !vk || !rn_vk_supports_ray_tracing(vk))
        return @"Hardware ray tracing is unavailable on this Vulkan device";
    switch (kind) {
    case RN_ACCEL_OP_BUILD:
    case RN_ACCEL_OP_REFIT: {
        rn_vk_accel_build_desc vkDesc;
        rn_vk_accel_geom *geoms = NULL;
        uint64_t *blasAddrs = NULL;
        if (!rn_mtl_translate_accel_desc(desc, YES, &vkDesc, &geoms, &blasAddrs, NULL))
            return @"Unsupported acceleration structure descriptor";
        rn_vk_accel_struct *dstAs = [dst ensureCreatedForKind:vkDesc.is_tlas ? 1 : 0];
        rn_vk_accel_struct *srcAs = (kind == RN_ACCEL_OP_REFIT && src) ? [src ensureCreatedForKind:vkDesc.is_tlas ? 1 : 0] : NULL;
        int rc = dstAs ? rn_vk_accel_batch_build(batch, dstAs, srcAs, &vkDesc, scratch ? scratch->b : NULL, scratchOffset) : 1;
        free(geoms);
        free(blasAddrs);
        return rc == 0 ? nil : @"Acceleration structure build failed";
    }
    case RN_ACCEL_OP_COPY:
    case RN_ACCEL_OP_COMPACT: {
        if (!src || !src->as || !dst) return @"Invalid acceleration structure copy operands";
        rn_vk_accel_struct *dstAs = [dst ensureCreatedForKind:src->kindFlag];
        if (!dstAs) return @"Could not create destination acceleration structure";
        int rc = rn_vk_accel_batch_copy(batch, src->as, dstAs, kind == RN_ACCEL_OP_COMPACT ? 1 : 0);
        return rc == 0 ? nil : @"Acceleration structure copy failed";
    }
    case RN_ACCEL_OP_WRITE_COMPACTED_SIZE: {
        if (!src || !src->as || !sizeBuf || !sizeBuf->b) return @"Invalid compacted size query operands";
        int rc = rn_vk_accel_batch_write_compacted_size(batch, src->as, sizeBuf->b, sizeOffset, size32 ? 1 : 0);
        return rc == 0 ? nil : @"Writing compacted acceleration structure size failed";
    }
    }
    return nil;
}
- (NSString *)runOnDevice:(rn_vk *)vk {
    if (!vk || !rn_vk_supports_ray_tracing(vk))
        return @"Hardware ray tracing is unavailable on this Vulkan device";
    rn_vk_accel_batch *batch = rn_vk_accel_batch_begin(vk);
    if (!batch) return @"Could not begin acceleration structure batch";
    NSString *err = [self encodeIntoBatch:batch device:vk];
    int frc = rn_vk_accel_batch_finish(batch, err == nil);
    if (err) return err;
    return frc == 0 ? nil : @"Acceleration structure submission failed";
}
@end

@interface RedNaviMTLAccelerationStructureCommandEncoder : NSObject <MTLAccelerationStructureCommandEncoder> {
@public
    RedNaviMTLCommandBuffer *cb;
    NSString *label_;
    RNEncoderInfo *info;
    NSMutableArray *postCounterOps;
    BOOL ended;
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c;
@end

@implementation RedNaviMTLAccelerationStructureCommandEncoder
+ (void)load {
    class_addProtocol(self, @protocol(MTLAccelerationStructureCommandEncoder));
    class_addProtocol(self, @protocol(MTLCommandEncoder));
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c {
    if ((self = [super init])) { cb = c; }
    return self;
}
- (id<MTLDevice>)device { return cb->dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; if (info) info->label_ = label_; }
- (uint64_t)globalTraceObjectID { return (uint64_t)(uintptr_t)self; }
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset {
    if (![accelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]] || !descriptor) {
        [cb fail:@"Invalid acceleration structure or descriptor for build"];
        return;
    }
    RNAccelOp *op = [RNAccelOp new];
    op->kind = RN_ACCEL_OP_BUILD;
    op->dst = (RedNaviMTLAccelerationStructure *)accelerationStructure;
    op->desc = [descriptor copy];
    op->scratch = [scratchBuffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)scratchBuffer : nil;
    op->scratchOffset = scratchBufferOffset;
    [cb->records addObject:op];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destinationAccelerationStructure
                     scratchBuffer:(id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset {
    if (![sourceAccelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]] || !descriptor) {
        [cb fail:@"Invalid acceleration structure or descriptor for refit"];
        return;
    }
    id<MTLAccelerationStructure> dest = destinationAccelerationStructure ?: sourceAccelerationStructure;
    if (![dest isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        [cb fail:@"Invalid destination acceleration structure for refit"];
        return;
    }
    RNAccelOp *op = [RNAccelOp new];
    op->kind = RN_ACCEL_OP_REFIT;
    op->src = (RedNaviMTLAccelerationStructure *)sourceAccelerationStructure;
    op->dst = (RedNaviMTLAccelerationStructure *)dest;
    op->desc = [descriptor copy];
    op->scratch = [scratchBuffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)scratchBuffer : nil;
    op->scratchOffset = scratchBufferOffset;
    [cb->records addObject:op];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
                        descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destinationAccelerationStructure
                     scratchBuffer:(id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset
                           options:(MTLAccelerationStructureRefitOptions)options {
    (void)options;
    [self refitAccelerationStructure:sourceAccelerationStructure descriptor:descriptor
                         destination:destinationAccelerationStructure
                       scratchBuffer:scratchBuffer scratchBufferOffset:scratchBufferOffset];
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
          toAccelerationStructure:(id<MTLAccelerationStructure>)destinationAccelerationStructure {
    if (![sourceAccelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]] ||
        ![destinationAccelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        [cb fail:@"Invalid acceleration structures for copy"];
        return;
    }
    RNAccelOp *op = [RNAccelOp new];
    op->kind = RN_ACCEL_OP_COPY;
    op->src = (RedNaviMTLAccelerationStructure *)sourceAccelerationStructure;
    op->dst = (RedNaviMTLAccelerationStructure *)destinationAccelerationStructure;
    [cb->records addObject:op];
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)sourceAccelerationStructure
                    toAccelerationStructure:(id<MTLAccelerationStructure>)destinationAccelerationStructure {
    if (![sourceAccelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]] ||
        ![destinationAccelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        [cb fail:@"Invalid acceleration structures for compaction"];
        return;
    }
    RNAccelOp *op = [RNAccelOp new];
    op->kind = RN_ACCEL_OP_COMPACT;
    op->src = (RedNaviMTLAccelerationStructure *)sourceAccelerationStructure;
    op->dst = (RedNaviMTLAccelerationStructure *)destinationAccelerationStructure;
    [cb->records addObject:op];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)accelerationStructure
                                       toBuffer:(id<MTLBuffer>)buffer
                                         offset:(NSUInteger)offset
                                   sizeDataType:(MTLDataType)sizeDataType {
    if (![accelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]] ||
        ![buffer isKindOfClass:[RedNaviMTLBuffer class]]) {
        [cb fail:@"Invalid operands for writeCompactedAccelerationStructureSize"];
        return;
    }
    RNAccelOp *op = [RNAccelOp new];
    op->kind = RN_ACCEL_OP_WRITE_COMPACTED_SIZE;
    op->src = (RedNaviMTLAccelerationStructure *)accelerationStructure;
    op->sizeBuf = (RedNaviMTLBuffer *)buffer;
    op->sizeOffset = offset;
    op->size32 = (sizeDataType == MTLDataTypeUInt);
    [cb->records addObject:op];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)accelerationStructure
                                       toBuffer:(id<MTLBuffer>)buffer
                                         offset:(NSUInteger)offset {
    [self writeCompactedAccelerationStructureSize:accelerationStructure toBuffer:buffer offset:offset sizeDataType:MTLDataTypeULong];
}
- (void)updateFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, NO)]; }
- (void)waitForFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, YES)]; }
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { rn_encoder_use_resource(cb, resource, usage); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_resource(cb, resources[i], usage);
}
- (void)useHeap:(id<MTLHeap>)heap { rn_encoder_use_heap(cb, heap); }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++) rn_encoder_use_heap(cb, heaps[i]);
}
- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer atSampleIndex:(NSUInteger)sampleIndex withBarrier:(BOOL)barrier {
    if (![sampleBuffer isKindOfClass:[RedNaviMTLCounterSampleBuffer class]]) return;
    RNCounterOp *op = [RNCounterOp new];
    op->kind = 0; op->csb = (RedNaviMTLCounterSampleBuffer *)sampleBuffer;
    op->index = (uint32_t)sampleIndex; op->bottomOfPipe = barrier;
    [cb->records addObject:op];
}
- (void)endEncoding {
    if (ended) return;
    ended = YES;
    if (postCounterOps.count) [cb->records addObjectsFromArray:postCounterOps];
    [cb endEncoderInfo:info label:label_];
}
@end
