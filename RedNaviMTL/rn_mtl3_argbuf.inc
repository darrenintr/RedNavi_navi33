// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Argument Buffers Tier 2 encoder (RedNaviMTLArgumentEncoder) and encoder
// resource residency tracking (useResource: / useHeap:).

static BOOL rn_arg_handle_type(MTLDataType t, uint32_t *outType) {
    switch (t) {
    case MTLDataTypePointer: *outType = RN_ARG_BUFFER; return YES;
    case MTLDataTypeTexture: *outType = RN_ARG_TEXTURE; return YES;
    case MTLDataTypeSampler: *outType = RN_ARG_SAMPLER; return YES;
    case MTLDataTypeIndirectCommandBuffer: *outType = RN_ARG_ICB; return YES;
    case MTLDataTypeComputePipeline: *outType = RN_ARG_COMPUTE_PSO; return YES;
    case MTLDataTypeRenderPipeline: *outType = RN_ARG_RENDER_PSO; return YES;
    case MTLDataTypeVisibleFunctionTable: *outType = RN_ARG_VISIBLE_FUNC_TABLE; return YES;
    case MTLDataTypeIntersectionFunctionTable: *outType = RN_ARG_INTERSECTION_FUNC_TABLE; return YES;
    case MTLDataTypePrimitiveAccelerationStructure:
    case MTLDataTypeInstanceAccelerationStructure: *outType = RN_ARG_ACCEL_STRUCT; return YES;
    default: return NO;
    }
}

static BOOL rn_arg_type_layout(MTLDataType t, uint64_t *size, uint64_t *alignment, uint32_t *argType) {
    if (rn_arg_handle_type(t, argType)) {
        *size = 8;
        *alignment = 8;
        return YES;
    }
    if (rn_inline_type_layout(t, size, alignment)) {
        *argType = RN_ARG_CONSTANT;
        return YES;
    }
    /* Handle 64-bit integer and bfloat/double types not covered by inline-only helper. */
    switch (t) {
    case MTLDataTypeLong: case MTLDataTypeULong:
        *size = 8; *alignment = 8; *argType = RN_ARG_CONSTANT; return YES;
    case MTLDataTypeLong2: case MTLDataTypeULong2:
        *size = 16; *alignment = 16; *argType = RN_ARG_CONSTANT; return YES;
    case MTLDataTypeLong3: case MTLDataTypeULong3:
    case MTLDataTypeLong4: case MTLDataTypeULong4:
        *size = 32; *alignment = 32; *argType = RN_ARG_CONSTANT; return YES;
    default:
        return NO;
    }
}

@interface RedNaviMTLArgumentEncoder : NSObject {
@public
    id<MTLDevice> dev;
    NSString *label_;
    NSData *tables_;      /* rn_air_arg_table[] */
    NSData *entries_;     /* rn_air_arg_entry[] */
    uint32_t tableIdx_;
    uint64_t length_, alignment_;
    RedNaviMTLBuffer *dst;
    NSUInteger base;
}
+ (instancetype)encoderWithDevice:(id<MTLDevice>)device
                           tables:(NSData *)tables
                          entries:(NSData *)entries
                       tableIndex:(uint32_t)tableIndex;
@end

@implementation RedNaviMTLArgumentEncoder
+ (void)load { class_addProtocol(self, @protocol(MTLArgumentEncoder)); }

+ (instancetype)encoderWithDevice:(id<MTLDevice>)device
                           tables:(NSData *)tables
                          entries:(NSData *)entries
                       tableIndex:(uint32_t)tableIndex {
    const uint32_t tcount = (uint32_t)(tables.length / sizeof(rn_air_arg_table));
    const uint32_t ecount = (uint32_t)(entries.length / sizeof(rn_air_arg_entry));
    if (!tables || tableIndex >= tcount) return nil;
    const rn_air_arg_table *tbl = &((const rn_air_arg_table *)tables.bytes)[tableIndex];
    if (tbl->entry_start > ecount || tbl->entry_count > ecount - tbl->entry_start) return nil;
    if (!tbl->alignment || (tbl->alignment & (tbl->alignment - 1))) return nil;
    RedNaviMTLArgumentEncoder *e = [RedNaviMTLArgumentEncoder new];
    e->dev = device;
    e->tables_ = tables;
    e->entries_ = entries;
    e->tableIdx_ = tableIndex;
    e->length_ = tbl->encoded_length;
    e->alignment_ = tbl->alignment;
    return e;
}

- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (void)setLabel:(NSString *)l { label_ = [l copy]; }
- (NSUInteger)encodedLength { return (NSUInteger)length_; }
- (NSUInteger)alignment { return (NSUInteger)alignment_; }

- (const rn_air_arg_entry *)findEntryAtIndex:(NSUInteger)index elementOffset:(uint64_t *)outOffset {
    const rn_air_arg_table *tbl = &((const rn_air_arg_table *)tables_.bytes)[tableIdx_];
    const rn_air_arg_entry *ents = (const rn_air_arg_entry *)entries_.bytes;
    /* Later descriptor overrides earlier one on index overlap (Metal rule). */
    for (uint32_t i = tbl->entry_count; i-- > 0;) {
        const rn_air_arg_entry *e = &ents[tbl->entry_start + i];
        if (index < e->index || index - e->index >= e->count) continue;
        if (outOffset) *outOffset = e->offset + (uint64_t)(index - e->index) * e->stride;
        return e;
    }
    return NULL;
}

- (BOOL)attachBuffer:(id<MTLBuffer>)buffer atOffset:(uint64_t)offset {
    dst = nil;
    base = 0;
    if (![buffer isKindOfClass:[RedNaviMTLBuffer class]]) return NO;
    RedNaviMTLBuffer *b = (RedNaviMTLBuffer *)buffer;
    if ([b storageMode] == MTLStorageModePrivate || [b isAliasable]) return NO;
    const uint8_t *contents = [b contents];
    if (!contents) return NO;
    if (offset > b->len || length_ > b->len - offset) return NO;
    dst = b;
    base = (NSUInteger)offset;
    return YES;
}

- (void)setArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    if (!buffer) { dst = nil; base = 0; return; }
    (void)[self attachBuffer:buffer atOffset:offset];
}

- (void)setArgumentBuffer:(id<MTLBuffer>)buffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)element {
    dst = nil;
    base = 0;
    if (!buffer) return;
    uint64_t step, total;
    if (__builtin_mul_overflow((uint64_t)element, length_, &step) ||
        __builtin_add_overflow(step, (uint64_t)startOffset, &total)) return;
    (void)[self attachBuffer:buffer atOffset:total];
}

- (void)writeU64:(uint64_t)value atIndex:(NSUInteger)index {
    if (!dst) return;
    uint8_t *contents = [dst contents];
    if (!contents) return;
    uint64_t off = 0;
    const rn_air_arg_entry *e = [self findEntryAtIndex:index elementOffset:&off];
    if (!e || e->size < 8 || off > length_ - 8 || base + off + 8 > dst->len) return;
    rn_store_buffer_bytes(dst, contents + base + off, &value, sizeof(value));
}

- (void *)constantDataAtIndex:(NSUInteger)index {
    if (!dst) return NULL;
    uint8_t *contents = [dst contents];
    if (!contents) return NULL;
    uint64_t off = 0;
    const rn_air_arg_entry *e = [self findEntryAtIndex:index elementOffset:&off];
    if (!e || off >= length_ || base + off >= dst->len) return NULL;
    return contents + base + off;
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    uint64_t val = 0;
    if (buffer) {
        const uint64_t addr = [buffer gpuAddress];
        if (addr) val = addr + (uint64_t)offset;
    }
    [self writeU64:val atIndex:index];
}

- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers
           offsets:(const NSUInteger [])offsets
         withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setBuffer:(buffers ? buffers[i] : nil)
                 offset:(offsets ? offsets[i] : 0)
                atIndex:range.location + i];
    }
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    const uint64_t val = texture ? [texture gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setTexture:(textures ? textures[i] : nil) atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    const uint64_t val = sampler ? [sampler gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setSamplerState:(samplers ? samplers[i] : nil) atIndex:range.location + i];
    }
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index {
    const uint64_t val = pipeline ? [pipeline gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __unsafe_unretained [])pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setRenderPipelineState:(pipelines ? pipelines[i] : nil) atIndex:range.location + i];
    }
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index {
    const uint64_t val = pipeline ? [pipeline gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __unsafe_unretained [])pipelines withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setComputePipelineState:(pipelines ? pipelines[i] : nil) atIndex:range.location + i];
    }
}

- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb atIndex:(NSUInteger)index {
    const uint64_t val = icb ? [icb gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __unsafe_unretained [])icbs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setIndirectCommandBuffer:(icbs ? icbs[i] : nil) atIndex:range.location + i];
    }
}

- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)accelerationStructure atIndex:(NSUInteger)index {
    const uint64_t val = accelerationStructure ? [accelerationStructure gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setAccelerationStructures:(const id<MTLAccelerationStructure> __unsafe_unretained [])accelerationStructures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setAccelerationStructure:(accelerationStructures ? accelerationStructures[i] : nil) atIndex:range.location + i];
    }
}

- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)visibleFunctionTable atIndex:(NSUInteger)index {
    const uint64_t val = visibleFunctionTable ? [visibleFunctionTable gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setVisibleFunctionTable:(tables ? tables[i] : nil) atIndex:range.location + i];
    }
}

- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)intersectionFunctionTable atIndex:(NSUInteger)index {
    const uint64_t val = intersectionFunctionTable ? [intersectionFunctionTable gpuResourceID]._impl : 0;
    [self writeU64:val atIndex:index];
}

- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __unsafe_unretained [])tables withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++) {
        [self setIntersectionFunctionTable:(tables ? tables[i] : nil) atIndex:range.location + i];
    }
}

- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index {
    const rn_air_arg_entry *e = [self findEntryAtIndex:index elementOffset:NULL];
    if (!e || e->arg_type != RN_ARG_BUFFER || e->nested_table < 0) return nil;
    return (id)[RedNaviMTLArgumentEncoder encoderWithDevice:dev
                                                     tables:tables_
                                                    entries:entries_
                                                 tableIndex:(uint32_t)e->nested_table];
}
@end

static id<MTLArgumentEncoder> rn_descriptor_argument_encoder(id<MTLDevice> dev, NSArray<MTLArgumentDescriptor *> *descs) {
    if (![descs isKindOfClass:[NSArray class]] || !descs.count || descs.count > 4096) return nil;
    /* Try translator's exact ArgumentBufferLayout::from_descriptors first when available. */
    if (rn_air_has_argument_layout(NULL)) {
        NSMutableData *raw = [NSMutableData dataWithLength:descs.count * sizeof(rn_air_arg_desc)];
        rn_air_arg_desc *arr = (rn_air_arg_desc *)raw.mutableBytes;
        NSUInteger n = 0;
        for (MTLArgumentDescriptor *d in descs) {
            if (![d isKindOfClass:[MTLArgumentDescriptor class]]) return nil;
            if (d.index > UINT32_MAX || d.arrayLength > UINT32_MAX || d.constantBlockAlignment > UINT32_MAX) return nil;
            arr[n++] = (rn_air_arg_desc){
                .data_type = (uint32_t)d.dataType,
                .index = (uint32_t)d.index,
                .array_length = (uint32_t)d.arrayLength,
                .constant_block_alignment = (uint32_t)d.constantBlockAlignment,
            };
        }
        rn_air_arg_layout layout = {0};
        char err[256] = "";
        if (!rn_air_get_argument_layout_from_descs(NULL, arr, (unsigned)n, &layout, err, sizeof(err))) {
            NSData *tData = [NSData dataWithBytesNoCopy:layout.tables length:layout.table_count * sizeof(rn_air_arg_table) freeWhenDone:YES];
            NSData *eData = [NSData dataWithBytesNoCopy:layout.entries length:layout.entry_count * sizeof(rn_air_arg_entry) freeWhenDone:YES];
            return (id)[RedNaviMTLArgumentEncoder encoderWithDevice:dev tables:tData entries:eData tableIndex:0];
        }
    }
    /* Local fallback implementing Metal's exact descriptor layout rules for all handle + constant types. */
    for (id obj in descs) {
        if (![obj isKindOfClass:[MTLArgumentDescriptor class]]) return nil;
    }
    NSArray<MTLArgumentDescriptor *> *sorted = [descs sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
        if (a.index < b.index) return NSOrderedAscending;
        if (a.index > b.index) return NSOrderedDescending;
        return NSOrderedSame;
    }];
    NSMutableData *eData = [NSMutableData dataWithLength:sorted.count * sizeof(rn_air_arg_entry)];
    rn_air_arg_entry *out = (rn_air_arg_entry *)eData.mutableBytes;
    uint64_t end = 0, layoutAlign = 1;
    BOOL prevWasConst = NO;
    NSUInteger n = 0;
    for (MTLArgumentDescriptor *d in sorted) {
        uint64_t size = 0, align = 0;
        uint32_t argType = 0;
        if (!rn_arg_type_layout(d.dataType, &size, &align, &argType)) return nil;
        if (align > layoutAlign) layoutAlign = align;
        const NSUInteger index = d.index, blockAlign = d.constantBlockAlignment;
        const uint64_t count = d.arrayLength ? d.arrayLength : 1;
        if (index > UINT32_MAX || count > UINT32_MAX || index > UINT32_MAX - (count - 1)) return nil;
        if (blockAlign) {
            if (argType != RN_ARG_CONSTANT || prevWasConst || (blockAlign & (blockAlign - 1))) return nil;
            if (blockAlign > align) align = blockAlign;
        }
        prevWasConst = (argType == RN_ARG_CONSTANT);
        uint64_t offset, total, aligned;
        if (__builtin_add_overflow(end, align - 1, &aligned)) return nil;
        offset = aligned & ~(align - 1);
        if (__builtin_mul_overflow(size, count, &total) || __builtin_add_overflow(offset, total, &end)) return nil;
        out[n++] = (rn_air_arg_entry){
            .index = (uint32_t)index,
            .count = (uint32_t)count,
            .arg_type = argType,
            .nested_table = -1,
            .offset = offset,
            .stride = size,
            .size = size,
        };
    }
    uint64_t padded;
    if (__builtin_add_overflow(end, layoutAlign - 1, &padded)) return nil;
    const uint64_t length = padded & ~(layoutAlign - 1);
    rn_air_arg_table root = {
        .encoded_length = length,
        .alignment = layoutAlign,
        .entry_start = 0,
        .entry_count = (uint32_t)n,
    };
    NSData *tData = [NSData dataWithBytes:&root length:sizeof(root)];
    return (id)[RedNaviMTLArgumentEncoder encoderWithDevice:dev tables:tData entries:eData tableIndex:0];
}

static void rn_encoder_use_resource(RedNaviMTLCommandBuffer *cb, id<MTLResource> res, MTLResourceUsage usage) {
    if (!cb || !res) return;
    if (!cb->usedResources) cb->usedResources = [NSMutableArray new];
    [cb->usedResources addObject:res];
    if ([res isKindOfClass:[RedNaviMTLTexture class]]) {
        RedNaviMTLTexture *tex = (RedNaviMTLTexture *)res;
        if (tex->img) {
            rn_vk *vk = rn_vk_shared();
            if (tex->surf) [tex syncFromSurface];
            if (vk) rn_vk_heap_image_mark_dirty(vk, tex->img);
        }
        if (usage & MTLResourceUsageWrite) {
            if (!cb->usedWriteTextures) cb->usedWriteTextures = [NSMutableSet new];
            [cb->usedWriteTextures addObject:tex];
        }
    }
}

static void rn_encoder_use_heap(RedNaviMTLCommandBuffer *cb, id<MTLHeap> heap) {
    if (!cb || !heap) return;
    if (!cb->usedResources) cb->usedResources = [NSMutableArray new];
    [cb->usedResources addObject:heap];
}
