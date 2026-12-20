// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

static BOOL rn_mtl4_render_texture(id<MTLTexture> _Nullable texture, id<MTLDevice> device) {
    return !texture || rn_mtl4_texture_on_device(texture, device);
}

static MTLRenderPassDescriptor * _Nullable rn_mtl4_render_pass(id<MTLDevice> device, MTL4RenderPassDescriptor *descriptor,
    rn_vk_visibility_policy *visibilityPolicy) {
    if (!descriptor || descriptor.rasterizationRateMap || descriptor.imageblockSampleLength || descriptor.threadgroupMemoryLength ||
        descriptor.tileWidth || descriptor.tileHeight || [descriptor getSamplePositions:NULL count:0])
        return nil;
    MTLRenderPassDepthAttachmentDescriptor *depth = descriptor.depthAttachment;
    MTLRenderPassStencilAttachmentDescriptor *stencil = descriptor.stencilAttachment;
    if (!rn_mtl4_render_texture(depth.texture, device) || !rn_mtl4_render_texture(depth.resolveTexture, device) ||
        !rn_mtl4_render_texture(stencil.texture, device) || !rn_mtl4_render_texture(stencil.resolveTexture, device))
        return nil;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLBuffer> visibility = descriptor.visibilityResultBuffer;
    if (visibility) {
        if (!rn_mtl4_buffer_range(visibility, device, 0, sizeof(uint64_t))) return nil;
        switch (descriptor.visibilityResultType) {
        case MTLVisibilityResultTypeReset: *visibilityPolicy = RN_VK_VISIBILITY_RESET; break;
        case MTLVisibilityResultTypeAccumulate: *visibilityPolicy = RN_VK_VISIBILITY_ACCUMULATE; break;
        default: return nil;
        }
    }
    pass.visibilityResultBuffer = visibility;
    for (NSUInteger i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *attachment = descriptor.colorAttachments[i];
        if (!rn_mtl4_render_texture(attachment.texture, device) || !rn_mtl4_render_texture(attachment.resolveTexture, device))
            return nil;
        pass.colorAttachments[i] = attachment;
    }
    pass.depthAttachment = depth;
    pass.stencilAttachment = stencil;
    pass.renderTargetArrayLength = descriptor.renderTargetArrayLength;
    pass.renderTargetWidth = descriptor.renderTargetWidth;
    pass.renderTargetHeight = descriptor.renderTargetHeight;
    pass.defaultRasterSampleCount = descriptor.defaultRasterSampleCount;
    return pass;
}

// Metal 4 moves depth and stencil formats from the pipeline descriptor to
// the render pass. Cache a legacy pipeline per compatible attachment pair.
@interface RNMetal4RenderPipeline : NSObject <MTLRenderPipelineState>
@property (readonly) BOOL inheritsColorAttachmentMapping;
@property (readonly, nullable) MTLRenderPipelineReflection *reflection;
- (instancetype)initWithTemplate:(MTLRenderPipelineDescriptor *)baseTemplate
                           state:(id<MTLRenderPipelineState>)state
                      reflection:(nullable MTLRenderPipelineReflection *)reflection inheritsColorMapping:(BOOL)inherits;
- (nullable id<MTLRenderPipelineState>)stateForDepthFormat:(MTLPixelFormat)depth
                                            stencilFormat:(MTLPixelFormat)stencil
                                                     error:(NSError * _Nullable * _Nullable)error;
@end

@implementation RNMetal4RenderPipeline {
    MTLRenderPipelineDescriptor *_template;
    id<MTLRenderPipelineState> _base;
    NSMutableDictionary<NSNumber *, id<MTLRenderPipelineState>> *_variants;
}
- (instancetype)initWithTemplate:(MTLRenderPipelineDescriptor *)baseTemplate
                           state:(id<MTLRenderPipelineState>)state
                      reflection:(nullable MTLRenderPipelineReflection *)reflection inheritsColorMapping:(BOOL)inherits {
    if ((self = [super init])) {
        _template = [baseTemplate copy];
        _base = state;
        _reflection = reflection;
        _inheritsColorAttachmentMapping = inherits;
        _variants = [NSMutableDictionary new];
    }
    return self;
}
- (id<MTLDevice>)device { return _base.device; }
- (nullable NSString *)label { return _base.label; }
- (nullable id<MTLRenderPipelineState>)stateForDepthFormat:(MTLPixelFormat)depth
                                            stencilFormat:(MTLPixelFormat)stencil
                                                     error:(NSError * _Nullable * _Nullable)error {
    if (depth == MTLPixelFormatInvalid && stencil == MTLPixelFormatInvalid) return _base;
    const uint64_t key = ((uint64_t)depth << 32) | (uint32_t)stencil;
    @synchronized (self) {
        id<MTLRenderPipelineState> state = _variants[@(key)];
        if (!state) {
            MTLRenderPipelineDescriptor *descriptor = [_template copy];
            descriptor.depthAttachmentPixelFormat = depth;
            descriptor.stencilAttachmentPixelFormat = stencil;
            NSError *buildError = nil;
            state = [_base.device newRenderPipelineStateWithDescriptor:descriptor error:&buildError];
            if (buildError) {
                if (error) *error = buildError;
                return nil;
            }
            if (state) _variants[@(key)] = state;
        }
        return state;
    }
}
- (BOOL)respondsToSelector:(SEL)selector {
    return [super respondsToSelector:selector] || [_base respondsToSelector:selector];
}
- (nullable id)forwardingTargetForSelector:(SEL)selector {
    if ([_base respondsToSelector:selector]) return _base;
    return [super forwardingTargetForSelector:selector];
}
@end

static BOOL rn_mtl4_is_render_pipeline(id<MTLRenderPipelineState> __unsafe_unretained _Nullable state) {
    static Class g_cls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ g_cls = [RNMetal4RenderPipeline class]; });
    return object_getClass(state) == g_cls;
}

static BOOL rn_mtl4_pipeline_inherits_color_mapping(id<MTLRenderPipelineState> __unsafe_unretained state) {
    return rn_mtl4_is_render_pipeline(state) && ((RNMetal4RenderPipeline *)state).inheritsColorAttachmentMapping;
}

static BOOL rn_mtl4_read_color_mapping(MTLLogicalToPhysicalColorAttachmentMap * _Nullable map, uint32_t *out) {
    uint32_t mapping = RN_VK_COLOR_MAP_IDENTITY;
    if (map) {
        mapping = 0;
        for (NSUInteger i = 0; i < 8; i++) {
            const NSUInteger physical = [map getPhysicalIndexForLogicalIndex:i];
            if (physical >= 8) return NO;
            mapping |= (uint32_t)physical << (3 * i);
        }
    }
    *out = mapping;
    return YES;
}

static id<MTLRenderPipelineState> _Nullable rn_mtl4_resolve_render_pipeline(id<MTLRenderPipelineState> state,
    MTLPixelFormat depth, MTLPixelFormat stencil, NSError * _Nullable * _Nullable error) {
    return [(RNMetal4RenderPipeline *)state stateForDepthFormat:depth stencilFormat:stencil error:error];
}

@interface RNMetal4RenderEncoder : NSObject <MTL4RenderCommandEncoder>
@property (nullable, copy, atomic) NSString *label;
@property (nullable, readonly, nonatomic) id<MTL4CommandBuffer> commandBuffer;
- (instancetype)initWithCommandBuffer:(RNMetal4CommandBuffer *)commandBuffer
                               backing:(id<MTLRenderCommandEncoder>)backing
                            depthFormat:(MTLPixelFormat)depth
                          stencilFormat:(MTLPixelFormat)stencil;
@end

@implementation RNMetal4RenderEncoder {
    __weak RNMetal4CommandBuffer *_owner;
    id<MTLRenderCommandEncoder> _backing;
    RedNaviMTLRenderPipelineState *_pipeline;
    RNMetal4ArgumentTable *_tables[2];
    MTLPixelFormat _depthFormat, _stencilFormat;
    BOOL _barrierAfterPass;
    uint32_t _appliedBufMask[2];
    rn_tex_mask _appliedTexMask[2];
    uint16_t _appliedSampMask[2];
}
- (instancetype)initWithCommandBuffer:(RNMetal4CommandBuffer *)commandBuffer
                               backing:(id<MTLRenderCommandEncoder>)backing
                            depthFormat:(MTLPixelFormat)depth
                          stencilFormat:(MTLPixelFormat)stencil {
    if ((self = [super init])) {
        _owner = commandBuffer;
        _backing = backing;
        _depthFormat = depth;
        _stencilFormat = stencil;
    }
    return self;
}
- (nullable id<MTL4CommandBuffer>)commandBuffer { return _owner; }
- (NSUInteger)tileWidth { return 0; }
- (NSUInteger)tileHeight { return 0; }
- (void)setColorAttachmentMap:(nullable MTLLogicalToPhysicalColorAttachmentMap *)map {
    rn_mtl4_require(_owner && _backing, @"Render encoder has ended");
    RedNaviMTLRenderCommandEncoder *backing = (RedNaviMTLRenderCommandEncoder *)_backing;
    RNRenderPass *pass = [backing renderPass];
    rn_mtl4_require(pass && pass->supportsColorAttachmentMapping, @"Render pass did not enable color attachment mapping");
    uint32_t mapping = 0;
    rn_mtl4_require(rn_mtl4_read_color_mapping(map, &mapping), @"Color attachment map indices must be between 0 and 7");
    [backing setDrawColorAttachmentMapping:mapping];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    const BOOL metal4Pipeline = rn_mtl4_is_render_pipeline(pipeline);
    const BOOL inheritsColorMapping = rn_mtl4_pipeline_inherits_color_mapping(pipeline);
    rn_mtl4_require((metal4Pipeline || [pipeline isKindOfClass:[RedNaviMTLRenderPipelineState class]]) &&
                    pipeline.device == owner.device,
                    @"Render pipeline belongs to another device");
    if (metal4Pipeline) {
        NSError *error = nil;
        pipeline = rn_mtl4_resolve_render_pipeline(pipeline, _depthFormat, _stencilFormat, &error);
        rn_mtl4_require(pipeline != nil, error.localizedDescription ?: @"Render pipeline rejected the attachment formats");
    }
    RedNaviMTLRenderPipelineState *state = (RedNaviMTLRenderPipelineState *)pipeline;
    rn_mtl4_require(state->depthFormat == rn_pipeline_depth_format(_depthFormat, _stencilFormat),
                    @"Render pipeline does not match the pass attachments");
    _pipeline = state;
    [_backing setRenderPipelineState:pipeline];
    [(RedNaviMTLRenderCommandEncoder *)_backing setInheritsColorAttachmentMapping:inheritsColorMapping];
}
NS_ASSUME_NONNULL_END
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    rn_mtl4_require(!state || ([state isKindOfClass:[RedNaviMTLDepthStencilState class]] && state.device == owner.device),
                    @"Depth/stencil state belongs to another device");
    [_backing setDepthStencilState:state];
}
NS_ASSUME_NONNULL_BEGIN
// Inherit the protocol's nullability. The Xcode 26.3 SDK declares this
// parameter nonnull, and the 26.5 SDK declares it nullable.
NS_ASSUME_NONNULL_END
- (void)setArgumentTable:(id<MTL4ArgumentTable>)table atStages:(MTLRenderStages)stages {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    rn_mtl4_require(!table || ([table isKindOfClass:[RNMetal4ArgumentTable class]] && table.device == owner.device),
                    @"Argument table belongs to another device");
    rn_mtl4_require(!(stages & ~(MTLRenderStageVertex | MTLRenderStageFragment)),
                    @"Argument tables support the vertex and fragment stages");
    if (stages & MTLRenderStageVertex) _tables[0] = (RNMetal4ArgumentTable *)table;
    if (stages & MTLRenderStageFragment) _tables[1] = (RNMetal4ArgumentTable *)table;
}
NS_ASSUME_NONNULL_BEGIN
- (void)applyDrawBindings {
    rn_mtl4_require(_owner && _backing && _pipeline, @"Draw needs an open encoder and a render pipeline");
    RNMetal4BindingSnapshot vertex = {0}, fragment = {0};
    rn_mtl4_snapshot_bindings(_tables[0], &vertex);
    rn_mtl4_snapshot_bindings(_tables[1], &fragment);
    rn_mtl4_validate_bindings(&vertex, _pipeline->n[0], _pipeline->kind[0], _pipeline->mi[0], _pipeline->count[0]);
    rn_mtl4_validate_bindings(&fragment, _pipeline->n[1], _pipeline->kind[1], _pipeline->mi[1], _pipeline->count[1]);
    for (unsigned i = 0; i < _pipeline->nvlayout; i++) {
        const unsigned slot = _pipeline->vlayout[i].binding;
        rn_mtl4_require(slot < RN_MTL_MAX_BUFFERS && vertex.buffers[slot], @"A vertex attribute buffer binding is missing");
        if (_pipeline->dynamicVstrideMask & (1u << slot)) {
            rn_mtl4_require((vertex.strideMask & (1u << slot)) != 0, @"A dynamic vertex attribute stride is missing");
            rn_mtl4_require(!vertex.strides[slot] || vertex.strides[slot] >= _pipeline->minDynamicVstride[slot],
                            @"The vertex attribute stride is smaller than its attribute layout");
        }
    }
    for (uint32_t m = vertex.bufMask | _appliedBufMask[0]; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        if (_pipeline->dynamicVstrideMask & (1u << i))
            [_backing setVertexBuffer:(id)vertex.buffers[i] offset:vertex.offsets[i] attributeStride:vertex.strides[i] atIndex:i];
        else
            [_backing setVertexBuffer:(id)vertex.buffers[i] offset:vertex.offsets[i] atIndex:i];
    }
    for (uint32_t m = fragment.bufMask | _appliedBufMask[1]; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        [_backing setFragmentBuffer:(id)fragment.buffers[i] offset:fragment.offsets[i] atIndex:i];
    }
    for (rn_tex_mask m = vertex.texMask | _appliedTexMask[0]; m; ) {
        const unsigned i = rn_tm_pop(&m);
        [_backing setVertexTexture:(id)vertex.textures[i] atIndex:i];
    }
    for (rn_tex_mask m = fragment.texMask | _appliedTexMask[1]; m; ) {
        const unsigned i = rn_tm_pop(&m);
        [_backing setFragmentTexture:(id)fragment.textures[i] atIndex:i];
    }
    for (uint32_t m = vertex.sampMask | _appliedSampMask[0]; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        [_backing setVertexSamplerState:(id)vertex.samplers[i] atIndex:i];
    }
    for (uint32_t m = fragment.sampMask | _appliedSampMask[1]; m; m &= m - 1) {
        const unsigned i = (unsigned)__builtin_ctz(m);
        [_backing setFragmentSamplerState:(id)fragment.samplers[i] atIndex:i];
    }
    _appliedBufMask[0] = vertex.bufMask;
    _appliedBufMask[1] = fragment.bufMask;
    _appliedTexMask[0] = vertex.texMask;
    _appliedTexMask[1] = fragment.texMask;
    _appliedSampMask[0] = vertex.sampMask;
    _appliedSampMask[1] = fragment.sampMask;
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:primitive vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances {
    [self drawPrimitives:primitive vertexStart:start vertexCount:count instanceCount:instances baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base {
    [self applyDrawBindings];
    [_backing drawPrimitives:primitive vertexStart:start vertexCount:count instanceCount:instances baseInstance:base];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length {
    [self drawIndexedPrimitives:primitive indexCount:count indexType:type indexBuffer:address indexBufferLength:length
                 instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances {
    [self drawIndexedPrimitives:primitive indexCount:count indexType:type indexBuffer:address indexBufferLength:length
                 instanceCount:instances baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexCount:(NSUInteger)count indexType:(MTLIndexType)type
                  indexBuffer:(MTLGPUAddress)address indexBufferLength:(NSUInteger)length instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)vertex baseInstance:(NSUInteger)instance {
    [self applyDrawBindings];
    rn_mtl4_require(type == MTLIndexTypeUInt16 || type == MTLIndexTypeUInt32, @"Invalid index type");
    const NSUInteger stride = type == MTLIndexTypeUInt16 ? 2 : 4;
    NSUInteger offset = 0;
    RedNaviMTLBuffer *buffer = rn_mtl4_resolve_address(_owner.device, address, &offset);
    rn_mtl4_require(buffer && !(address % stride) && !(length % stride) &&
                    length <= buffer->len - offset && count <= length / stride, @"Indexed draw range is outside the index buffer");
    [_backing drawIndexedPrimitives:primitive indexCount:count indexType:type indexBuffer:(id)buffer indexBufferOffset:offset
                       instanceCount:instances baseVertex:vertex baseInstance:instance];
}
- (RedNaviMTLBuffer *)resolveIndirectDrawAddress:(MTLGPUAddress)address length:(NSUInteger)length offset:(NSUInteger *)offset {
    RedNaviMTLBuffer *buffer = rn_mtl4_resolve_address(_owner.device, address, offset);
    rn_mtl4_require(buffer && !(address % 4) && length <= buffer->len - *offset,
                    @"Indirect draw arguments are outside a live buffer or misaligned");
    return buffer;
}
- (void)drawPrimitives:(MTLPrimitiveType)primitive indirectBuffer:(MTLGPUAddress)address {
    [self applyDrawBindings];
    NSUInteger offset = 0;
    RedNaviMTLBuffer *args = [self resolveIndirectDrawAddress:address length:sizeof(MTLDrawPrimitivesIndirectArguments) offset:&offset];
    RedNaviMTLRenderCommandEncoder *encoder = (RedNaviMTLRenderCommandEncoder *)_backing;
    RNDraw *draw = [encoder recordIndirectDraw:primitive buffer:(id)args offset:offset
                                    indexBuffer:nil indexOffset:0 indexType:MTLIndexTypeUInt16];
    if (draw) draw->requiresIndirectFirstInstance = YES;
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitive indexType:(MTLIndexType)type
                  indexBuffer:(MTLGPUAddress)indexAddress indexBufferLength:(NSUInteger)length
               indirectBuffer:(MTLGPUAddress)argumentAddress {
    [self applyDrawBindings];
    rn_mtl4_require(type == MTLIndexTypeUInt16 || type == MTLIndexTypeUInt32, @"Invalid index type");
    const NSUInteger indexSize = type == MTLIndexTypeUInt16 ? 2 : 4;
    NSUInteger indexOffset = 0, argumentOffset = 0;
    RedNaviMTLBuffer *indices = rn_mtl4_resolve_address(_owner.device, indexAddress, &indexOffset);
    rn_mtl4_require(indices && length && !(indexAddress % indexSize) && !(length % indexSize) &&
                    length <= indices->len - indexOffset, @"Indirect indexed draw range is outside a live buffer or misaligned");
    RedNaviMTLBuffer *args = [self resolveIndirectDrawAddress:argumentAddress
        length:sizeof(MTLDrawIndexedPrimitivesIndirectArguments) offset:&argumentOffset];
    RedNaviMTLRenderCommandEncoder *encoder = (RedNaviMTLRenderCommandEncoder *)_backing;
    RNDraw *draw = [encoder recordIndirectDraw:primitive buffer:(id)args offset:argumentOffset
                                    indexBuffer:(id)indices indexOffset:indexOffset indexType:type];
    if (draw) {
        draw->indexLength = length;
        draw->requiresIndirectFirstInstance = YES;
    }
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    rn_mtl4_require(mode == MTLVisibilityResultModeDisabled || mode == MTLVisibilityResultModeBoolean ||
                    mode == MTLVisibilityResultModeCounting, @"Unknown visibility result mode");
    if (mode != MTLVisibilityResultModeDisabled) {
        RNRenderPass *pass = [(RedNaviMTLRenderCommandEncoder *)_backing renderPass];
        rn_mtl4_require(pass && pass->visibilityBuffer && !(offset % sizeof(uint64_t)) &&
                        rn_mtl4_buffer_range((id)pass->visibilityBuffer, owner.device, offset, sizeof(uint64_t)),
                        @"Visibility result offset is outside the buffer or misaligned");
    }
    [_backing setVisibilityResultMode:mode offset:offset];
}
- (void)writeTimestampWithGranularity:(MTL4TimestampGranularity)granularity afterStage:(MTLRenderStages)stages
                             intoHeap:(id<MTL4CounterHeap>)heap atIndex:(NSUInteger)index {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    rn_mtl4_require(granularity == MTL4TimestampGranularityRelaxed || granularity == MTL4TimestampGranularityPrecise,
                    @"Unknown timestamp granularity");
    rn_mtl4_require(stages && !(stages & ~(MTLRenderStageVertex | MTLRenderStageFragment)),
                    @"Render timestamps support vertex and fragment stages");
    RNMetal4CounterHeap *checked = rn_mtl4_check_counter_heap(owner.device, heap);
    rn_mtl4_require(index < checked.count, @"Timestamp index is outside the heap");
    RNRenderPass *pass = [(RedNaviMTLRenderCommandEncoder *)_backing renderPass];
    RNRenderTimestamp *timestamp = [RNRenderTimestamp new];
    timestamp->buffer = checked->storage;
    timestamp->offset = index * sizeof(MTL4TimestampHeapEntry);
    timestamp->afterDraws = pass->drawCount;
    timestamp->stage = stages & MTLRenderStageFragment ? RN_VK_TIMESTAMP_FRAGMENT : RN_VK_TIMESTAMP_VERTEX;
    if (!pass->timestamps) pass->timestamps = [NSMutableArray new];
    [pass->timestamps addObject:timestamp];
}
- (void)barrierAfterQueueStages:(MTLStages)after beforeStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    if (rn_mtl4_barrier_needed(after, before, visibility)) rn_mtl4_add_barrier(owner);
}
- (void)barrierAfterStages:(MTLStages)after beforeQueueStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    rn_mtl4_require(_owner && _backing, @"Render encoder has ended");
    if (rn_mtl4_barrier_needed(after, before, visibility)) _barrierAfterPass = YES;
}
- (void)barrierAfterEncoderStages:(MTLStages)after beforeEncoderStages:(MTLStages)before visibilityOptions:(MTL4VisibilityOptions)visibility {
    rn_mtl4_require(_owner && _backing, @"Render encoder has ended");
    const MTLRenderStages stages = MTLRenderStageVertex | MTLRenderStageFragment;
    if (rn_mtl4_barrier_needed(after, before, visibility))
        [_backing memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures | MTLBarrierScopeRenderTargets
                            afterStages:stages beforeStages:stages];
}
- (void)updateFence:(id<MTLFence>)fence afterEncoderStages:(MTLStages)stages {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    rn_mtl4_require([fence isKindOfClass:[RedNaviMTLFence class]] && fence.device == owner.device,
                    @"Fence belongs to another device");
    if (rn_mtl4_barrier_needed(stages, MTLStageAll, MTL4VisibilityOptionDevice))
        [_backing updateFence:fence afterStages:MTLRenderStageVertex | MTLRenderStageFragment];
}
- (void)waitForFence:(id<MTLFence>)fence beforeEncoderStages:(MTLStages)stages {
    RNMetal4CommandBuffer *owner = _owner;
    rn_mtl4_require(owner && _backing, @"Render encoder has ended");
    rn_mtl4_require([fence isKindOfClass:[RedNaviMTLFence class]] && fence.device == owner.device,
                    @"Fence belongs to another device");
    if (rn_mtl4_barrier_needed(MTLStageAll, stages, MTL4VisibilityOptionDevice))
        [_backing waitForFence:fence beforeStages:MTLRenderStageVertex | MTLRenderStageFragment];
}
- (void)endEncoding {
    RNMetal4CommandBuffer *owner = _owner;
    @synchronized (owner.device) {
        rn_mtl4_require(owner && _backing, @"Render encoder has ended");
        _backing.label = self.label;
        [_backing endEncoding];
        if (_barrierAfterPass) rn_mtl4_add_barrier(owner);
        _backing = nil;
        _owner = nil;
        _pipeline = nil;
        _tables[0] = _tables[1] = nil;
        owner->encoderOpen = NO;
    }
}
static BOOL rn_mtl4_render_forwards(SEL selector) {
    return selector == @selector(setViewport:) || selector == @selector(setViewports:count:) ||
           selector == @selector(setScissorRect:) || selector == @selector(setScissorRects:count:) ||
           selector == @selector(setCullMode:) || selector == @selector(setDepthClipMode:) ||
           selector == @selector(setDepthBias:slopeScale:clamp:) || selector == @selector(setFrontFacingWinding:) ||
           selector == @selector(setTriangleFillMode:) || selector == @selector(setBlendColorRed:green:blue:alpha:) ||
           selector == @selector(setColorStoreAction:atIndex:) || selector == @selector(setDepthStoreAction:) ||
           selector == @selector(setStencilStoreAction:) || selector == @selector(setStencilReferenceValue:) ||
           selector == @selector(setStencilFrontReferenceValue:backReferenceValue:) || selector == @selector(insertDebugSignpost:) ||
           selector == @selector(pushDebugGroup:) || selector == @selector(popDebugGroup);
}
- (BOOL)respondsToSelector:(SEL)selector {
    return [super respondsToSelector:selector] ||
        (_owner && rn_mtl4_render_forwards(selector) && [_backing respondsToSelector:selector]);
}
- (nullable id)forwardingTargetForSelector:(SEL)selector {
    if (_owner && rn_mtl4_render_forwards(selector)) return _backing;
    return [super forwardingTargetForSelector:selector];
}
@end

NS_ASSUME_NONNULL_END
