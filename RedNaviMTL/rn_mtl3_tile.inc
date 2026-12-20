// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 2/3 Tile Shaders (MTLTileRenderPipelineDescriptor + dispatchThreadsPerTile:).
// Lowered via rn_air_translate_tile_pipeline to a Vulkan compute shader operating directly
// on the pass's color attachments bound as RN_VK_TILE_ATTACHMENT storage images.

@interface RNTileStageState : NSObject {
@public
    uint32_t bufMask, bytesMask, accelMask, tgMask;
    rn_tex_mask texMask;
    uint16_t sampMask;
    RedNaviMTLBuffer *bufs[RN_MTL_MAX_BUFFERS];
    uint64_t offs[RN_MTL_MAX_BUFFERS];
    const void *bytesPtr[RN_MTL_MAX_BUFFERS];
    uint32_t bytesLen[RN_MTL_MAX_BUFFERS];
    RNByteSlabOwner *bytesOwner;
    RedNaviMTLTexture *texs[RN_MTL_MAX_TEXTURES];
    RedNaviMTLSamplerState *samps[RN_MTL_MAX_SAMPLERS];
    BOOL hasSampLod[RN_MTL_MAX_SAMPLERS];
    float sampLodMin[RN_MTL_MAX_SAMPLERS], sampLodMax[RN_MTL_MAX_SAMPLERS];
    RedNaviMTLAccelerationStructure *accels[RN_MTL_MAX_BUFFERS];
    uint32_t tgBytes[RN_MTL_MAX_THREADGROUP];
}
- (instancetype)snapshotCopy;
@end

@implementation RNTileStageState
- (instancetype)snapshotCopy {
    RNTileStageState *c = [RNTileStageState new];
    c->bufMask = bufMask; c->bytesMask = bytesMask; c->texMask = texMask;
    c->sampMask = sampMask; c->accelMask = accelMask; c->tgMask = tgMask;
    c->bytesOwner = bytesOwner;
    for (uint32_t m = bufMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        c->bufs[i] = bufs[i]; c->offs[i] = offs[i];
    }
    for (uint32_t m = bytesMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        c->bytesPtr[i] = bytesPtr[i]; c->bytesLen[i] = bytesLen[i];
    }
    for (rn_tex_mask m = texMask; m; ) {
        const unsigned i = rn_tm_pop(&m);
        c->texs[i] = texs[i];
    }
    for (uint16_t m = sampMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        c->samps[i] = samps[i];
        c->hasSampLod[i] = hasSampLod[i];
        c->sampLodMin[i] = sampLodMin[i];
        c->sampLodMax[i] = sampLodMax[i];
    }
    for (uint32_t m = accelMask; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        c->accels[i] = accels[i];
    }
    if (tgMask) memcpy(c->tgBytes, tgBytes, sizeof(tgBytes));
    return c;
}
@end

@interface RNTileDispatch : NSObject {
@public
    RedNaviMTLRenderPipelineState *pso;
    RNTileStageState *state;
    MTLSize threadsPerTile;
    RedNaviMTLTexture *colorTex[8];
    unsigned nt;
    uint32_t passW, passH;
}
- (NSString *)runOnDevice:(rn_vk *)vk;
@end

@implementation RNTileDispatch
- (NSString *)runOnDevice:(rn_vk *)vk {
    if (!vk || !pso || !pso->isTile || !pso->tileCompute)
        return @"Tile shader dispatch requires a valid compiled tile pipeline";
    rn_vk_arg av[RN_VK_MAX_BINDINGS];
    NSMutableArray<NSValue *> *temps = [NSMutableArray new];
    RNTileStageState *st = state;
    unsigned aip = 0;
    for (unsigned i = 0; i < pso->n[0]; i++) {
        const unsigned cnt = pso->count[0][i] ? pso->count[0][i] : 1u;
        const unsigned rawKind = pso->kind[0][i];
        const unsigned k = rawKind & 0xffu;
        const unsigned slot = pso->mi[0][i] & 0xffffu;
        if (k == RN_VK_TILE_ATTACHMENT) {
            if (slot >= nt || !colorTex[slot] || !colorTex[slot]->img) {
                rn_finish_uploads(vk, temps, NO);
                return [NSString stringWithFormat:@"tile shader reads attachment %u, pass has %u", slot, nt];
            }
            av[aip] = (rn_vk_arg){.image = colorTex[slot]->img};
            aip += cnt;
            continue;
        }
        unsigned oneKind = rawKind, oneMi = slot, oneCnt = cnt;
        NSString *why = rn_bind_args(vk, NULL, 1, &oneKind, &oneMi, &oneCnt,
            st ? st->bufMask : 0, st ? st->bytesMask : 0, st ? st->texMask : 0, st ? st->sampMask : 0, st ? st->accelMask : 0,
            st ? st->bufs : NULL, st ? st->offs : NULL, st ? st->bytesPtr : NULL, st ? st->bytesLen : NULL,
            st ? st->texs : NULL, st ? st->samps : NULL,
            st ? (id __unsafe_unretained const *)st->accels : NULL,
            st ? st->hasSampLod : NULL, st ? st->sampLodMin : NULL, st ? st->sampLodMax : NULL,
            &av[aip], temps, rn_vk_compute_constants(pso->tileCompute), NULL);
        if (why) { rn_finish_uploads(vk, temps, NO); return why; }
        aip += cnt;
    }
    const uint32_t lw = threadsPerTile.width ? (uint32_t)threadsPerTile.width : 16u;
    const uint32_t lh = threadsPerTile.height ? (uint32_t)threadsPerTile.height : 16u;
    const uint32_t ld = threadsPerTile.depth ? (uint32_t)threadsPerTile.depth : 1u;
    const uint32_t W = passW ? passW : lw;
    const uint32_t H = passH ? passH : lh;
    const uint32_t groups[3] = {(W + lw - 1u) / lw, (H + lh - 1u) / lh, 1u};
    const uint32_t local[3] = {lw, lh, ld};
    rn_vk_compute_set_tile_runtime(pso->tileCompute, W, H, lw, lh);
    int rc = rn_vk_dispatch(vk, pso->tileCompute, av, NULL, groups, local);
    rn_finish_uploads(vk, temps, rc == 0);
    if (rc == 0) {
        for (unsigned c = 0; c < nt; c++)
            if (colorTex[c] && colorTex[c]->img) rn_vk_image_mark_gpu_wrote(vk, colorTex[c]->img);
    }
    return rc == 0 ? nil : [NSString stringWithFormat:@"tile dispatch failed (%d)", rc];
}
@end

static RedNaviMTLRenderPipelineState *rn_tile_pso_from_descriptor(id<MTLDevice> dev, MTLTileRenderPipelineDescriptor *desc,
        MTLPipelineOption opts, MTLRenderPipelineReflection *__autoreleasing *refl, NSError **error) {
    if (error) *error = nil;
    if (refl) *refl = nil;
    if (rn_archive_requires_hit(opts, error)) return nil;
    if (!rn_caps_answer("supportsTileShaders", NULL)) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
            userInfo:@{NSLocalizedDescriptionKey: @"Tile shaders are unavailable on this device"}];
        return nil;
    }
    if (!desc || ![desc.tileFunction isKindOfClass:[RedNaviMTLFunction class]]) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
            userInfo:@{NSLocalizedDescriptionKey: @"tile render pipeline requires a RedNavi tileFunction"}];
        return nil;
    }
    RedNaviMTLFunction *tf = (RedNaviMTLFunction *)desc.tileFunction;
    if (!tf->bitcode.length) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
            userInfo:@{NSLocalizedDescriptionKey: @"tileFunction has no AIR bitcode"}];
        return nil;
    }
    NSData * __attribute__((objc_precise_lifetime)) tConsts = rn_fc_storage(tf->fcs);
    if (!tConsts) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported
            userInfo:@{NSLocalizedDescriptionKey: @"tileFunction has too many function constants"}];
        return nil;
    }
    NSMutableArray<RedNaviMTLFunction *> *tLinkFns = [NSMutableArray new];
    NSMutableArray<NSNumber *> *tLinkFlags = [NSMutableArray new];
    if ([desc respondsToSelector:@selector(linkedFunctions)] && desc.linkedFunctions) {
        NSString *lerr = rn_collect_linked_functions(dev, desc.linkedFunctions, tLinkFns, tLinkFlags, NULL);
        if (lerr) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                userInfo:@{NSLocalizedDescriptionKey: lerr}];
            return nil;
        }
    }
    NSMutableData * __attribute__((objc_precise_lifetime)) tLinkStore = nil;
    NSMutableArray<NSData *> * __attribute__((objc_precise_lifetime)) tLinkConsts = nil;
    NSArray<RedNaviMTLFunctionHandle *> *tHandles = nil;
    if (tLinkFns.count) {
        NSString *lerr = rn_pack_linked_functions(dev, tLinkFns, tLinkFlags, YES, &tLinkStore, &tLinkConsts, &tHandles);
        if (lerr) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                userInfo:@{NSLocalizedDescriptionKey: lerr}];
            return nil;
        }
    }
    NSMutableArray<NSData *> *tDynModules = [NSMutableArray new];
    NSMutableArray<id<MTLDynamicLibrary>> *tDynRetained = [NSMutableArray new];
    if ([desc respondsToSelector:@selector(preloadedLibraries)] && desc.preloadedLibraries.count) {
        NSString *derr = rn_dynamic_collect(dev, tf, desc.preloadedLibraries, tDynModules, tDynRetained);
        if (derr) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                userInfo:@{NSLocalizedDescriptionKey: derr}];
            return nil;
        }
    }
    rn_air_dynamic_library tLibs[RN_AIR_MAX_DYNAMIC_LIBRARIES];
    unsigned ntLibs = tDynModules.count ? rn_dynamic_module_args(tDynModules, tLibs) : 0;
    rn_air_stage_input tileIn = {
        .bitcode = tf->bitcode.bytes, .bytes = tf->bitcode.length, .entry = tf->name.UTF8String,
        .consts = tConsts.length ? tConsts.bytes : NULL, .nconsts = (uint32_t)tf->fcs.count,
        .links = tLinkStore.bytes, .nlinks = (uint32_t)tLinkFns.count,
        .libraries = ntLibs ? tLibs : NULL, .nlibraries = ntLibs,
    };
    rn_air_tile_desc td = {0};
    td.raster_sample_count = (uint32_t)(desc.rasterSampleCount ? desc.rasterSampleCount : 1);
    td.threadgroup_size_matches_tile_size = desc.threadgroupSizeMatchesTileSize ? 1u : 0u;
    td.max_total_threads_per_threadgroup = (uint32_t)desc.maxTotalThreadsPerThreadgroup;
    td.max_call_stack_depth = [desc respondsToSelector:@selector(maxCallStackDepth)] ? (uint32_t)desc.maxCallStackDepth : 1u;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLTileRenderPipelineColorAttachmentDescriptor *ca = desc.colorAttachments[i];
        if (ca && ca.pixelFormat != MTLPixelFormatInvalid)
            td.color_formats[i] = (uint32_t)ca.pixelFormat;
    }
    rn_air_tile_result res = {0};
    char err[300] = "";
    int rc = rn_air_translate_tile_pipeline(NULL, &tileIn, &td, &res, err, sizeof(err));
    if (rc != 0 || !res.spirv_bytes) {
        if (res.spirv) rn_air_free(res.spirv, res.spirv_bytes);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithFormat:@"tile pipeline translation failed: %s", *err ? err : "unknown"]}];
        return nil;
    }
    RedNaviMTLRenderPipelineState *p = [RedNaviMTLRenderPipelineState new];
    p->dev = dev;
    p->label_ = [desc.label copy];
    p->isTile = YES;
    p->tileMatchesSize = desc.threadgroupSizeMatchesTileSize;
    p->samples = td.raster_sample_count;
    p->maxMeshThreads = res.max_total_threads_per_threadgroup ? res.max_total_threads_per_threadgroup :
        (desc.maxTotalThreadsPerThreadgroup ? desc.maxTotalThreadsPerThreadgroup : 1024);
    p->meshThreadExecWidth = res.thread_execution_width ? res.thread_execution_width : 32;
    uint32_t tilePushBytes = 0;
    for (unsigned bi = 0; bi < res.info.binding_count; bi++) {
        if (res.info.bindings[bi].kind == RN_AIR_PUSH_FIELD) {
            uint32_t end = res.info.bindings[bi].binding + res.info.bindings[bi].dim;
            if (end > tilePushBytes) tilePushBytes = end;
        }
    }
    NSString *bindErr = rn_collect_unified_set0_bindings(&res.info, p, tilePushBytes, res.uses_heap != 0);
    if (bindErr) {
        rn_air_free(res.spirv, res.spirv_bytes);
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
            userInfo:@{NSLocalizedDescriptionKey: bindErr}];
        return nil;
    }
    rn_vk *vk = rn_vk_shared();
    if (vk) {
        p->tileCompute = rn_vk_compute_create_full(vk, res.spirv, res.spirv_bytes, p->n[0], p->binds[0],
            p->stagePushBytes[0], 1, 0, 0, p->usesHeap ? 1 : 0, p->npushFields[0],
            p->npushFields[0] ? p->pushFields[0] : NULL);
        if (!p->tileCompute) {
            rn_air_free(res.spirv, res.spirv_bytes);
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure
                userInfo:@{NSLocalizedDescriptionKey: @"Vulkan refused tile compute pipeline"}];
            return nil;
        }
        rn_vk_compute_set_tile_specs(p->tileCompute, res.local_spec_ids, res.render_area_spec_ids, res.imageblock_spec_ids);
    }
    p->functionHandles[0] = tHandles;
    rn_air_free(res.spirv, res.spirv_bytes);
    return p;
}

@implementation RedNaviMTLRenderCommandEncoder (RNTile)
- (NSUInteger)tileWidth { return 16; }
- (NSUInteger)tileHeight { return 16; }
- (RNTileStageState *)ensureTileState {
    if (!tileState) tileState = [RNTileStageState new];
    return tileState;
}
- (void)setTileBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_BUFFERS) return;
    RNTileStageState *ts = [self ensureTileState];
    ts->bufs[index] = [buffer isKindOfClass:[RedNaviMTLBuffer class]] ? (RedNaviMTLBuffer *)buffer : nil;
    ts->offs[index] = offset;
    ts->bytesPtr[index] = NULL;
    ts->bytesLen[index] = 0;
    ts->bytesMask &= ~(1u << index);
    if (ts->bufs[index]) ts->bufMask |= 1u << index;
    else ts->bufMask &= ~(1u << index);
}
- (void)setTileBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTileBuffer:(buffers ? buffers[i] : nil) offset:(offsets ? offsets[i] : 0) atIndex:range.location + i];
}
- (void)setTileBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (tileState && index < RN_MTL_MAX_BUFFERS) tileState->offs[index] = offset;
}
- (void)setTileBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_BUFFERS) return;
    RNTileStageState *ts = [self ensureTileState];
    if (!ts->bytesOwner) ts->bytesOwner = [RNByteSlabOwner new];
    void *copy = rn_slab_alloc(&ts->bytesOwner->head, bytes, length, 16);
    if (!copy) { [cb fail:@"out of memory for tile setBytes"]; return; }
    ts->bytesPtr[index] = copy;
    ts->bytesLen[index] = (uint32_t)length;
    ts->bytesMask |= 1u << index;
    ts->bufs[index] = nil;
    ts->bufMask &= ~(1u << index);
}
- (void)setTileTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_TEXTURES) return;
    RNTileStageState *ts = [self ensureTileState];
    ts->texs[index] = [texture isKindOfClass:[RedNaviMTLTexture class]] ? (RedNaviMTLTexture *)texture : nil;
    if (ts->texs[index]) ts->texMask |= RN_TM_BIT(index);
    else ts->texMask &= ~RN_TM_BIT(index);
}
- (void)setTileTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTileTexture:(textures ? textures[i] : nil) atIndex:range.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    if (index >= RN_MTL_MAX_SAMPLERS) return;
    RNTileStageState *ts = [self ensureTileState];
    ts->samps[index] = [sampler isKindOfClass:[RedNaviMTLSamplerState class]] ? (RedNaviMTLSamplerState *)sampler : nil;
    ts->hasSampLod[index] = NO;
    if (ts->samps[index]) ts->sampMask |= (uint16_t)(1u << index);
    else ts->sampMask &= (uint16_t)~(1u << index);
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTileSamplerState:(samplers ? samplers[i] : nil) atIndex:range.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)index {
    [self setTileSamplerState:sampler atIndex:index];
    if (tileState && index < RN_MTL_MAX_SAMPLERS) {
        tileState->hasSampLod[index] = YES;
        tileState->sampLodMin[index] = lo;
        tileState->sampLodMax[index] = hi;
    }
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers lodMinClamps:(const float [])lo lodMaxClamps:(const float [])hi withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTileSamplerState:(samplers ? samplers[i] : nil) lodMinClamp:(lo ? lo[i] : 0.0f) lodMaxClamp:(hi ? hi[i] : 1000.0f) atIndex:range.location + i];
}
- (void)setTileVisibleFunctionTable:(id<MTLVisibleFunctionTable>)functionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [functionTable isKindOfClass:[RedNaviMTLVisibleFunctionTable class]]
        ? ((RedNaviMTLVisibleFunctionTable *)functionTable)->backingBuffer : nil;
    [self setTileBuffer:buf offset:0 atIndex:bufferIndex];
}
- (void)setTileVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])functionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTileVisibleFunctionTable:(functionTables ? functionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setTileIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atBufferIndex:(NSUInteger)bufferIndex {
    id<MTLBuffer> buf = [intersectionFunctionTable isKindOfClass:[RedNaviMTLIntersectionFunctionTable class]]
        ? ((RedNaviMTLIntersectionFunctionTable *)intersectionFunctionTable)->backingBuffer : nil;
    [self setTileBuffer:buf offset:0 atIndex:bufferIndex];
}
- (void)setTileIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])intersectionFunctionTables withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTileIntersectionFunctionTable:(intersectionFunctionTables ? intersectionFunctionTables[i] : nil) atBufferIndex:range.location + i];
}
- (void)setTileAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atBufferIndex:(NSUInteger)bufferIndex {
    if (bufferIndex >= RN_MTL_MAX_BUFFERS) return;
    RNTileStageState *ts = [self ensureTileState];
    if ([accelerationStructure isKindOfClass:[RedNaviMTLAccelerationStructure class]]) {
        ts->accels[bufferIndex] = (RedNaviMTLAccelerationStructure *)accelerationStructure;
        ts->accelMask |= 1u << bufferIndex;
    } else {
        ts->accels[bufferIndex] = nil;
        ts->accelMask &= ~(1u << bufferIndex);
    }
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    (void)offset;
    if (index >= RN_MTL_MAX_THREADGROUP) return;
    RNTileStageState *ts = [self ensureTileState];
    ts->tgBytes[index] = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
    if (length) ts->tgMask |= 1u << index;
    else ts->tgMask &= ~(1u << index);
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    if (!pso || !pso->isTile) { rn_log("dispatchThreadsPerTile without a tile pipeline"); return; }
    // Flush any preceding clears or draws in this render pass before running the tile compute shader.
    BOOL hasWork = pass->drawCount > 0 || pass->clearDepth || pass->clearStencil;
    for (unsigned i = 0; !hasWork && i < pass->nt; i++) if (pass->clear[i]) hasWork = YES;
    if (hasWork && !parallelChild) {
        RNRenderPass *pre = [RNRenderPass new];
        pre->nt = pass->nt;
        for (unsigned i = 0; i < pass->nt; i++) {
            pre->tex[i] = pass->tex[i];
            pre->clear[i] = pass->clear[i];
            pre->dontCare[i] = pass->dontCare[i];
            pre->store[i] = YES;
            pre->colorStoreAction[i] = MTLStoreActionStore;
            memcpy(pre->clearColor[i], pass->clearColor[i], sizeof(pre->clearColor[i]));
            pass->clear[i] = NO;
            pass->dontCare[i] = NO;
        }
        pre->depthTexture = pass->depthTexture;
        pre->depthTex = pass->depthTex;
        pre->depth = pass->depth;
        pre->depth.resolve = NULL;
        pre->depth.discard = 0;
        pre->clearDepth = pass->clearDepth;
        pre->clearStencil = pass->clearStencil;
        pre->depthValue = pass->depthValue;
        pre->stencilValue = pass->stencilValue;
        pre->hasDepthAttachment = pass->hasDepthAttachment;
        pre->hasStencilAttachment = pass->hasStencilAttachment;
        pre->depthStoreAction = MTLStoreActionStore;
        pre->stencilStoreAction = MTLStoreActionStore;
        pre->visibilityBuffer = pass->visibilityBuffer;
        pre->visibilityPolicy = pass->visibilityPolicy;
        pre->attachmentlessW = pass->attachmentlessW;
        pre->attachmentlessH = pass->attachmentlessH;
        pre->attachmentlessSamples = pass->attachmentlessSamples;
        pre->hasCustomPositions = pass->hasCustomPositions;
        pre->samplePositionCount = pass->samplePositionCount;
        memcpy(pre->samplePositions, pass->samplePositions, sizeof(pre->samplePositions));
        pre->vrsRateMap = pass->vrsRateMap;
        pre->draws = pass->draws;
        pre->drawCount = pass->drawCount;
        pre->drawCap = pass->drawCap;
        pre->byteSlabs = pass->byteSlabs;
        pre->retained = pass->retained;
        pre->retainedInlineCount = pass->retainedInlineCount;
        if (pass->retainedInlineCount)
            memcpy(pre->retainedInline, pass->retainedInline, pass->retainedInlineCount * sizeof(pre->retainedInline[0]));
        // pre owns the retained array. Its identity index can start empty.
        free(pass->seenOverflow);
        pass->seenOverflow = NULL;
        pass->seenCapacity = 0;
        memset(pass->seenPtrs, 0, sizeof(pass->seenPtrs));
        pre->timestamps = pass->timestamps;
        pre->hasICBDraws = pass->hasICBDraws;
        pre->singlePsoValid = pass->singlePsoValid;
        pre->singlePso = pass->singlePso;
        // Reset pass to continue loading after the tile dispatch (preserve depth & stencil across split).
        pass->clearDepth = pass->clearStencil = NO;
        pass->depth.clear_depth = pass->depth.clear_stencil = 0;
        pass->depthLoad = YES;
        pass->depth.discard = 0;
        pass->draws = NULL;
        pass->drawCount = pass->drawCap = 0;
        pass->byteSlabs = NULL;
        pass->retained = nil;
        pass->retainedInlineCount = 0;
        pass->seenCount = 0;
        pass->lastRetained = NULL;
        pass->timestamps = nil;
        pass->hasICBDraws = NO;
        pass->singlePsoValid = NO;
        pass->singlePso = nil;
        if (pass->icbRangeReads) { [cb->records addObjectsFromArray:pass->icbRangeReads]; pass->icbRangeReads = nil; }
        [cb->records addObject:pre];
    }
    RNTileDispatch *td = [RNTileDispatch new];
    td->pso = pso;
    td->state = tileState ? [tileState snapshotCopy] : nil;
    td->threadsPerTile = threadsPerTile;
    td->nt = pass->nt;
    uint32_t W = pass->attachmentlessW, H = pass->attachmentlessH;
    for (unsigned i = 0; i < pass->nt && i < 8; i++) {
        td->colorTex[i] = pass->tex[i];
        if (!W && pass->tex[i]) { W = (uint32_t)pass->tex[i]->w; H = (uint32_t)pass->tex[i]->h; }
    }
    if (!W && pass->depthTexture) { W = (uint32_t)pass->depthTexture->w; H = (uint32_t)pass->depthTexture->h; }
    td->passW = W;
    td->passH = H;
    [cb->records addObject:td];
}
@end

static void rn_tile_scan_textures(id rec, void (^note)(RedNaviMTLTexture *, BOOL, BOOL)) {
    if (!rec || !note || ![rec isKindOfClass:[RNTileDispatch class]]) return;
    RNTileDispatch *td = (RNTileDispatch *)rec;
    for (unsigned i = 0; i < td->nt && i < 8; i++)
        if (td->colorTex[i]) note(td->colorTex[i], YES, YES);
    if (td->state) {
        for (rn_tex_mask m = td->state->texMask; m; ) {
            const unsigned slot = rn_tm_pop(&m);
            if (td->state->texs[slot]) note(td->state->texs[slot], YES, NO);
        }
    }
}

static void rn_tile_scan_nocopy(id rec, NSMutableSet *out) {
    if (!rec || !out || ![rec isKindOfClass:[RNTileDispatch class]]) return;
    RNTileDispatch *td = (RNTileDispatch *)rec;
    if (!td->state) return;
    for (uint32_t m = td->state->bufMask; m; m &= m - 1) {
        const unsigned slot = (unsigned)__builtin_ctz(m);
        if (td->state->bufs[slot]) [out addObject:td->state->bufs[slot]];
    }
    for (rn_tex_mask m = td->state->texMask; m; ) {
        const unsigned slot = rn_tm_pop(&m);
        rn_note_texel_backing(out, td->state->texs[slot]);
    }
}
