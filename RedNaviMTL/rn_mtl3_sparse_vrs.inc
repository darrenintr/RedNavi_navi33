// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 2/3 Sparse Textures (MTLHeapTypeSparse + MTLResourceStateCommandEncoder),
// Variable Rate Shading (MTLRasterizationRateMap), and Programmable Sample Positions.

static uint32_t rn_sparse_page_bytes_for_enum(NSInteger sparsePageSize) {
    // MTLSparsePageSize16 = 101, MTLSparsePageSize64 = 102, MTLSparsePageSize256 = 103
    // RADV / GFX11 sparse hardware tiles require >= 64 KiB physical granularity.
    if (sparsePageSize == 103) return 262144u;
    return 65536u;
}

static MTLSize rn_mtl_sparse_tile_size(MTLTextureType textureType, MTLPixelFormat pixelFormat,
                                       NSUInteger sampleCount, uint32_t pageBytes) {
    rn_vk *vk = rn_vk_shared();
    const int vkFmt = rn_vk_format_of(pixelFormat);
    const rn_vk_image_type it = rn_image_type(textureType);
    uint32_t tw = 128, th = 128, td = 1, pb = pageBytes;
    if (vkFmt) {
        rn_vk_sparse_tile_size(vk, vkFmt, it, (unsigned)(sampleCount ? sampleCount : 1), &tw, &th, &td, &pb);
    }
    return MTLSizeMake(tw, th, td);
}

static void rn_mtl_convert_sparse_pixel_regions(const MTLRegion *pixelRegions, MTLRegion *tileRegions,
                                                MTLSize tileSize, MTLSparseTextureRegionAlignmentMode mode,
                                                NSUInteger numRegions) {
    if (!pixelRegions || !tileRegions) return;
    const NSUInteger tw = tileSize.width ? tileSize.width : 1;
    const NSUInteger th = tileSize.height ? tileSize.height : 1;
    const NSUInteger td = tileSize.depth ? tileSize.depth : 1;
    for (NSUInteger i = 0; i < numRegions; i++) {
        const MTLRegion p = pixelRegions[i];
        NSUInteger x0, y0, z0, x1, y1, z1;
        if (mode == MTLSparseTextureRegionAlignmentModeInward) {
            x0 = (p.origin.x + tw - 1) / tw;
            y0 = (p.origin.y + th - 1) / th;
            z0 = (p.origin.z + td - 1) / td;
            x1 = (p.origin.x + p.size.width) / tw;
            y1 = (p.origin.y + p.size.height) / th;
            z1 = (p.origin.z + p.size.depth) / td;
        } else {
            // MTLSparseTextureRegionAlignmentModeOutward
            x0 = p.origin.x / tw;
            y0 = p.origin.y / th;
            z0 = p.origin.z / td;
            x1 = (p.origin.x + p.size.width + tw - 1) / tw;
            y1 = (p.origin.y + p.size.height + th - 1) / th;
            z1 = (p.origin.z + p.size.depth + td - 1) / td;
        }
        tileRegions[i].origin = MTLOriginMake(x0, y0, z0);
        tileRegions[i].size = MTLSizeMake(x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0, z1 > z0 ? z1 - z0 : 0);
    }
}

static void rn_mtl_convert_sparse_tile_regions(const MTLRegion *tileRegions, MTLRegion *pixelRegions,
                                               MTLSize tileSize, NSUInteger numRegions) {
    if (!tileRegions || !pixelRegions) return;
    const NSUInteger tw = tileSize.width ? tileSize.width : 1;
    const NSUInteger th = tileSize.height ? tileSize.height : 1;
    const NSUInteger td = tileSize.depth ? tileSize.depth : 1;
    for (NSUInteger i = 0; i < numRegions; i++) {
        const MTLRegion t = tileRegions[i];
        pixelRegions[i].origin = MTLOriginMake(t.origin.x * tw, t.origin.y * th, t.origin.z * td);
        pixelRegions[i].size = MTLSizeMake(t.size.width * tw, t.size.height * th, t.size.depth * td);
    }
}

static void rn_mtl_default_sample_positions(MTLSamplePosition *positions, NSUInteger count) {
    if (!positions || !count) return;
    static const MTLSamplePosition s1[1] = {{0.5f, 0.5f}};
    static const MTLSamplePosition s2[2] = {{0.25f, 0.25f}, {0.75f, 0.75f}};
    static const MTLSamplePosition s4[4] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
    static const MTLSamplePosition s8[8] = {
        {0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f}, {0.3125f, 0.1875f},
        {0.1875f, 0.8125f}, {0.0625f, 0.4375f}, {0.6875f, 0.9375f}, {0.9375f, 0.0625f},
    };
    const MTLSamplePosition *src = (count == 1) ? s1 : (count == 2) ? s2 : (count == 4) ? s4 : (count == 8) ? s8 : NULL;
    if (src) {
        memcpy(positions, src, count * sizeof(*positions));
    } else {
        for (NSUInteger i = 0; i < count; i++) {
            positions[i].x = ((float)((i * 7 + 3) % 16) + 0.5f) / 16.0f;
            positions[i].y = ((float)((i * 11 + 5) % 16) + 0.5f) / 16.0f;
        }
    }
}

// Sparse texture mapping operation queued on a RedNaviMTLCommandBuffer.
@interface RNSparseOp : NSObject {
@public
    RedNaviMTLTexture *texture;
    RedNaviMTLTexture *dstTexture;      // non-nil for moveTextureMappingsFromTexture
    MTLSparseTextureMappingMode mode;
    MTLRegion region;
    NSUInteger mipLevel, slice;
    MTLOrigin dstOrigin;
    NSUInteger dstMip, dstSlice;
    RedNaviMTLBuffer *indirectBuf;
    NSUInteger indirectOff;
}
- (NSString *)runOnDevice:(rn_vk *)vk;
@end

@implementation RNSparseOp
- (NSString *)runOnDevice:(rn_vk *)vk {
    if (!vk || !texture || !texture->img || !texture->isSparse_)
        return nil; // host-only or non-sparse no-op
    if (dstTexture && dstTexture->img && dstTexture->isSparse_) {
        // Transfer existing physical heap pages from source tiles to destination tiles,
        // preserving texel contents whenever both textures share a sparse heap.
        int rc = rn_vk_sparse_move_image(vk, texture->img, (uint32_t)mipLevel, (uint32_t)slice,
            (uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
            dstTexture->img, (uint32_t)dstMip, (uint32_t)dstSlice,
            (uint32_t)dstOrigin.x, (uint32_t)dstOrigin.y, (uint32_t)dstOrigin.z,
            (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth);
        return rc == 0 ? nil : @"Sparse texture move mappings failed";
    }
    const int map = (mode == MTLSparseTextureMappingModeMap) ? 1 : 0;
    if (indirectBuf && indirectBuf->b) {
        if (rn_buf_user_gone(indirectBuf) || indirectBuf->aliasable)
            return @"Indirect sparse mapping buffer is no longer accessible";
        if (indirectOff > indirectBuf->len || indirectBuf->len - indirectOff < 4u)
            return @"Indirect sparse mapping buffer offset out of bounds";
        const uint8_t *raw = indirectBuf->userZeroCopy ? NULL : rn_vk_buffer_contents(indirectBuf->b);
        rn_vk_buffer *staging = NULL;
        size_t availBytes = indirectBuf->len - indirectOff;
        if (!raw) {
            // Private or imported storage: do not dereference caller pages.
            const size_t capBytes = availBytes > (64u << 10) ? (64u << 10) : availBytes;
            staging = rn_vk_buffer_create(vk, capBytes);
            if (!staging || !rn_vk_buffer_copy(vk, indirectBuf->b, indirectOff, staging, 0, capBytes)) {
                if (staging) rn_vk_buffer_destroy(vk, staging);
                return @"Indirect sparse mapping buffer GPU readback failed";
            }
            raw = (const uint8_t *)rn_vk_buffer_contents(staging);
            availBytes = capBytes;
        } else {
            raw += indirectOff;
        }
        if (!raw || availBytes < 4u) {
            if (staging) rn_vk_buffer_destroy(vk, staging);
            return @"Indirect sparse mapping buffer is unreadable";
        }
        uint32_t numMappings = 0;
        memcpy(&numMappings, raw, 4);
        const size_t avail = (availBytes - 4u) / sizeof(MTLMapIndirectArguments);
        if (numMappings > avail) numMappings = (uint32_t)avail;
        const MTLMapIndirectArguments *args = (const MTLMapIndirectArguments *)(raw + 4u);
        NSString *err = nil;
        if (numMappings > 0) {
            rn_vk_sparse_region *regs = calloc(numMappings, sizeof(*regs));
            if (!regs) {
                err = @"Out of memory batching indirect sparse mappings";
            } else {
                for (uint32_t i = 0; i < numMappings; i++) {
                    regs[i] = (rn_vk_sparse_region){
                        .mip = args[i].mipMapLevel, .slice = args[i].sliceId,
                        .tx = args[i].regionOriginX, .ty = args[i].regionOriginY, .tz = args[i].regionOriginZ,
                        .tw_cnt = args[i].regionSizeWidth, .th_cnt = args[i].regionSizeHeight, .td_cnt = args[i].regionSizeDepth,
                    };
                }
                if (rn_vk_sparse_bind_batch(vk, texture->img, regs, numMappings, map))
                    err = @"Sparse texture indirect mapping failed";
                free(regs);
            }
        }
        if (staging) rn_vk_buffer_destroy(vk, staging);
        return err;
    }
    int rc = rn_vk_sparse_bind_image(vk, texture->img, (uint32_t)mipLevel, (uint32_t)slice,
        (uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
        (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth, map);
    return rc == 0 ? nil : @"Sparse texture mapping failed";
}
@end

@interface RedNaviMTLResourceStateCommandEncoder : NSObject <MTLResourceStateCommandEncoder> {
@public
    RedNaviMTLCommandBuffer *cb;
    NSString *label_;
    RNEncoderInfo *info;
    NSMutableArray *postCounterOps;
    BOOL ended;
}
- (instancetype)initWithCommandBuffer:(RedNaviMTLCommandBuffer *)c;
@end

@implementation RedNaviMTLResourceStateCommandEncoder
+ (void)load {
    class_addProtocol(self, @protocol(MTLResourceStateCommandEncoder));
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
- (void)updateTextureMapping:(id<MTLTexture>)texture mode:(MTLSparseTextureMappingMode)mode
                      region:(MTLRegion)region mipLevel:(NSUInteger)mipLevel slice:(NSUInteger)slice {
    if (![texture isKindOfClass:[RedNaviMTLTexture class]]) return;
    RNSparseOp *op = [RNSparseOp new];
    op->texture = (RedNaviMTLTexture *)texture;
    op->mode = mode;
    op->region = region;
    op->mipLevel = mipLevel;
    op->slice = slice;
    [cb->records addObject:op];
}
- (void)updateTextureMappings:(id<MTLTexture>)texture mode:(MTLSparseTextureMappingMode)mode
                      regions:(const MTLRegion *)regions mipLevels:(const NSUInteger *)mipLevels
                       slices:(const NSUInteger *)slices numRegions:(NSUInteger)numRegions {
    if (!regions || !mipLevels || !slices) return;
    for (NSUInteger i = 0; i < numRegions; i++) {
        [self updateTextureMapping:texture mode:mode region:regions[i] mipLevel:mipLevels[i] slice:slices[i]];
    }
}
- (void)updateTextureMapping:(id<MTLTexture>)texture mode:(MTLSparseTextureMappingMode)mode
              indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (![texture isKindOfClass:[RedNaviMTLTexture class]] || ![indirectBuffer isKindOfClass:[RedNaviMTLBuffer class]]) return;
    RNSparseOp *op = [RNSparseOp new];
    op->texture = (RedNaviMTLTexture *)texture;
    op->mode = mode;
    op->indirectBuf = (RedNaviMTLBuffer *)indirectBuffer;
    op->indirectOff = indirectBufferOffset;
    [cb->records addObject:op];
}
- (void)moveTextureMappingsFromTexture:(id<MTLTexture>)sourceTexture sourceSlice:(NSUInteger)sourceSlice
                           sourceLevel:(NSUInteger)sourceLevel sourceOrigin:(MTLOrigin)sourceOrigin
                            sourceSize:(MTLSize)sourceSize toTexture:(id<MTLTexture>)destinationTexture
                      destinationSlice:(NSUInteger)destinationSlice destinationLevel:(NSUInteger)destinationLevel
                     destinationOrigin:(MTLOrigin)destinationOrigin {
    if (![sourceTexture isKindOfClass:[RedNaviMTLTexture class]] ||
        ![destinationTexture isKindOfClass:[RedNaviMTLTexture class]]) return;
    RNSparseOp *op = [RNSparseOp new];
    op->texture = (RedNaviMTLTexture *)sourceTexture;
    op->dstTexture = (RedNaviMTLTexture *)destinationTexture;
    op->region = MTLRegionMake3D(sourceOrigin.x, sourceOrigin.y, sourceOrigin.z, sourceSize.width, sourceSize.height, sourceSize.depth);
    op->mipLevel = sourceLevel;
    op->slice = sourceSlice;
    op->dstOrigin = destinationOrigin;
    op->dstMip = destinationLevel;
    op->dstSlice = destinationSlice;
    [cb->records addObject:op];
}
- (void)updateFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, NO)]; }
- (void)waitForFence:(id<MTLFence>)fence { [cb->records addObject:rn_fence_op(cb->dev, fence, YES)]; }
- (void)endEncoding {
    if (ended) return;
    ended = YES;
    if (postCounterOps.count) [cb->records addObjectsFromArray:postCounterOps];
    [cb endEncoderInfo:info label:label_];
}
@end

// Variable Rate Shading (MTLRasterizationRateMap) backed by VK_KHR_fragment_shading_rate.
typedef struct {
    uint32_t sampleW, sampleH;
    float *horiz;
    float *vert;
    float avgH, avgV;
    uint32_t physW, physH;
} RNVrsLayer;

@interface RedNaviMTLRasterizationRateMap : NSObject <MTLRasterizationRateMap> {
@public
    id<MTLDevice> dev;
    NSString *label_;
    MTLSize screenSize_;
    MTLSize granularity_;
    NSUInteger layerCount_;
    RNVrsLayer *layers_;
    uint32_t coarseRate[2]; // effective hardware fragment shading rate (1, 2, or 4 per axis)
    rn_vk_image *vrsImage;  // optional per-tile VK_FORMAT_R8_UINT shading rate attachment
}
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLRasterizationRateMapDescriptor *)desc;
@end

static uint32_t rn_vrs_rate_from_quality(float q) {
    if (q <= 0.30f) return 4u;
    if (q <= 0.65f) return 2u;
    return 1u;
}

@implementation RedNaviMTLRasterizationRateMap
+ (void)load { class_addProtocol(self, @protocol(MTLRasterizationRateMap)); }
- (instancetype)initWithDevice:(id<MTLDevice>)d descriptor:(MTLRasterizationRateMapDescriptor *)desc {
    if (!desc || !desc.screenSize.width || !desc.screenSize.height || !desc.layerCount) return nil;
    if (!(self = [super init])) return nil;
    dev = d;
    label_ = [desc.label copy];
    screenSize_ = MTLSizeMake(desc.screenSize.width, desc.screenSize.height, 0);
    uint32_t gw = 8, gh = 8;
    rn_vk_vrs_texel_size(rn_vk_shared(), &gw, &gh);
    granularity_ = MTLSizeMake(gw, gh, 0);
    layerCount_ = desc.layerCount;
    layers_ = calloc(layerCount_, sizeof(RNVrsLayer));
    if (!layers_) return nil;
    float minH = 1.0f, minV = 1.0f;
    for (NSUInteger i = 0; i < layerCount_; i++) {
        MTLRasterizationRateLayerDescriptor *ld = [desc layerAtIndex:i];
        RNVrsLayer *L = &layers_[i];
        if (ld && ld.sampleCount.width && ld.sampleCount.height) {
            L->sampleW = (uint32_t)ld.sampleCount.width;
            L->sampleH = (uint32_t)ld.sampleCount.height;
            L->horiz = calloc(L->sampleW, sizeof(float));
            L->vert = calloc(L->sampleH, sizeof(float));
            float sh = 0.0f, sv = 0.0f;
            for (uint32_t x = 0; x < L->sampleW; x++) {
                float q = ld.horizontalSampleStorage ? ld.horizontalSampleStorage[x] : 1.0f;
                if (q < 0.25f) q = 0.25f;
                if (q > 1.0f) q = 1.0f;
                L->horiz[x] = q;
                sh += q;
            }
            for (uint32_t y = 0; y < L->sampleH; y++) {
                float q = ld.verticalSampleStorage ? ld.verticalSampleStorage[y] : 1.0f;
                if (q < 0.25f) q = 0.25f;
                if (q > 1.0f) q = 1.0f;
                L->vert[y] = q;
                sv += q;
            }
            L->avgH = sh / (float)L->sampleW;
            L->avgV = sv / (float)L->sampleH;
        } else {
            L->avgH = 1.0f;
            L->avgV = 1.0f;
        }
        if (L->avgH < minH) minH = L->avgH;
        if (L->avgV < minV) minV = L->avgV;
        // Compute physical extent aligned to physical granularity, never exceeding screen size.
        uint32_t pw = (uint32_t)ceilf((float)screenSize_.width * L->avgH);
        uint32_t ph = (uint32_t)ceilf((float)screenSize_.height * L->avgV);
        if (pw < 1) pw = 1;
        if (ph < 1) ph = 1;
        if (pw > screenSize_.width) pw = (uint32_t)screenSize_.width;
        if (ph > screenSize_.height) ph = (uint32_t)screenSize_.height;
        L->physW = pw;
        L->physH = ph;
    }
    coarseRate[0] = rn_vrs_rate_from_quality(minH);
    coarseRate[1] = rn_vrs_rate_from_quality(minV);
    rn_vk *vk = rn_vk_shared();
    if (rn_vk_supports_attachment_shading_rate(vk) && gw && gh) {
        const uint32_t tileW = (uint32_t)((screenSize_.width + gw - 1) / gw);
        const uint32_t tileH = (uint32_t)((screenSize_.height + gh - 1) / gh);
        const size_t totalTiles = (size_t)tileW * (size_t)tileH * (size_t)layerCount_;
        if (tileW && tileH && totalTiles && totalTiles <= (4u << 20)) {
            uint8_t *rates = (uint8_t *)malloc(totalTiles);
            if (rates) {
                int anyNonUniform = 0;
                uint8_t firstCode = 0;
                for (NSUInteger li = 0; li < layerCount_; li++) {
                    const RNVrsLayer *L = &layers_[li];
                    uint8_t *dstLayer = rates + li * (size_t)tileW * (size_t)tileH;
                    for (uint32_t ty = 0; ty < tileH; ty++) {
                        float qv = L->avgV;
                        if (L->vert && L->sampleH) {
                            uint32_t sy = (uint32_t)(((uint64_t)(ty * 2u + 1u) * L->sampleH) / (2ull * tileH));
                            if (sy >= L->sampleH) sy = L->sampleH - 1u;
                            qv = L->vert[sy];
                        }
                        const uint32_t ry = rn_vrs_rate_from_quality(qv);
                        const uint8_t yCode = (ry >= 4u) ? 2u : ((ry >= 2u) ? 1u : 0u);
                        for (uint32_t tx = 0; tx < tileW; tx++) {
                            float qh = L->avgH;
                            if (L->horiz && L->sampleW) {
                                uint32_t sx = (uint32_t)(((uint64_t)(tx * 2u + 1u) * L->sampleW) / (2ull * tileW));
                                if (sx >= L->sampleW) sx = L->sampleW - 1u;
                                qh = L->horiz[sx];
                            }
                            const uint32_t rx = rn_vrs_rate_from_quality(qh);
                            const uint8_t xCode = (rx >= 4u) ? 2u : ((rx >= 2u) ? 1u : 0u);
                            const uint8_t code = (uint8_t)((xCode << 2) | yCode);
                            dstLayer[(size_t)ty * tileW + tx] = code;
                            if (li == 0 && ty == 0 && tx == 0) firstCode = code;
                            else if (code != firstCode) anyNonUniform = 1;
                        }
                    }
                }
                if (anyNonUniform || firstCode != 0u) {
                    vrsImage = rn_vk_vrs_image_create(vk, tileW, tileH, (uint32_t)layerCount_, rates);
                }
                free(rates);
            }
        }
    }
    return self;
}
- (void)dealloc {
    if (vrsImage) {
        rn_vk_image_destroy(rn_vk_shared(), vrsImage);
        vrsImage = NULL;
    }
    if (layers_) {
        for (NSUInteger i = 0; i < layerCount_; i++) {
            free(layers_[i].horiz);
            free(layers_[i].vert);
        }
        free(layers_);
    }
}
- (id<MTLDevice>)device { return dev; }
- (NSString *)label { return label_; }
- (MTLSize)screenSize { return screenSize_; }
- (MTLSize)physicalGranularity { return granularity_; }
- (NSUInteger)layerCount { return layerCount_; }
- (MTLSizeAndAlign)parameterBufferSizeAndAlign {
    // 16-byte header + 16 bytes per layer (screenW, screenH, physW, physH, scaleX, scaleY)
    MTLSizeAndAlign sa = { 16 + layerCount_ * 32, 16 };
    return sa;
}
- (void)copyParameterDataToBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset {
    if (![buffer isKindOfClass:[RedNaviMTLBuffer class]]) return;
    RedNaviMTLBuffer *b = (RedNaviMTLBuffer *)buffer;
    uint8_t *dst = (uint8_t *)b.contents;
    MTLSizeAndAlign sa = [self parameterBufferSizeAndAlign];
    if (!dst || offset > b->len || sa.size > b->len - offset) return;
    // Publish the header and all layers in one validated transfer. A
    // read-only tail must not leave the caller with a new layer count.
    uint8_t local[16 + 2 * 32];
    uint8_t *data = dst + offset;
    if (b->userPtr) data = sa.size <= sizeof(local) ? local : malloc(sa.size);
    if (!data) return;
    uint32_t hdr[4] = {(uint32_t)screenSize_.width, (uint32_t)screenSize_.height, (uint32_t)layerCount_, (uint32_t)granularity_.width};
    memcpy(data, hdr, sizeof(hdr));
    for (NSUInteger i = 0; i < layerCount_; i++) {
        const RNVrsLayer *L = &layers_[i];
        float vals[8] = {
            (float)L->physW, (float)L->physH, L->avgH, L->avgV,
            L->avgH > 0.0f ? (1.0f / L->avgH) : 1.0f,
            L->avgV > 0.0f ? (1.0f / L->avgV) : 1.0f,
            (float)granularity_.width, (float)granularity_.height,
        };
        memcpy(data + 16 + i * 32, vals, sizeof(vals));
    }
    if (data != dst + offset) {
        rn_store_buffer_bytes(b, dst + offset, data, sa.size);
        if (data != local) free(data);
    }
}
- (MTLSize)physicalSizeForLayer:(NSUInteger)layerIndex {
    if (layerIndex >= layerCount_) return MTLSizeMake(0, 0, 0);
    return MTLSizeMake(layers_[layerIndex].physW, layers_[layerIndex].physH, 0);
}
static float rn_vrs_screen_to_phys_1d(float coord, float screenSpan, const float *rates, uint32_t nzones, float physSpan) {
    if (!rates || !nzones || screenSpan <= 0.0f) return coord * (screenSpan > 0.0f ? (physSpan / screenSpan) : 1.0f);
    if (coord <= 0.0f) return 0.0f;
    if (coord >= screenSpan) return physSpan;
    const double zoneW = (double)screenSpan / (double)nzones;
    double total = 0.0;
    for (uint32_t i = 0; i < nzones; i++) total += zoneW * (double)rates[i];
    if (total <= 0.0) return coord;
    const double scale = (double)physSpan / total;
    double accum = 0.0;
    for (uint32_t i = 0; i < nzones; i++) {
        const double z0 = (double)i * zoneW;
        const double z1 = z0 + zoneW;
        const double dz = zoneW * (double)rates[i] * scale;
        if ((double)coord <= z1 || i + 1u == nzones) {
            const double t = ((double)coord - z0) / zoneW;
            return (float)(accum + t * dz);
        }
        accum += dz;
    }
    return physSpan;
}

static float rn_vrs_phys_to_screen_1d(float coord, float screenSpan, const float *rates, uint32_t nzones, float physSpan) {
    if (!rates || !nzones || physSpan <= 0.0f) return coord * (physSpan > 0.0f ? (screenSpan / physSpan) : 1.0f);
    if (coord <= 0.0f) return 0.0f;
    if (coord >= physSpan) return screenSpan;
    const double zoneW = (double)screenSpan / (double)nzones;
    double total = 0.0;
    for (uint32_t i = 0; i < nzones; i++) total += zoneW * (double)rates[i];
    if (total <= 0.0) return coord;
    const double scale = (double)physSpan / total;
    double accum = 0.0;
    for (uint32_t i = 0; i < nzones; i++) {
        const double dz = zoneW * (double)rates[i] * scale;
        if ((double)coord <= accum + dz || i + 1u == nzones) {
            const double t = dz > 0.0 ? (((double)coord - accum) / dz) : 0.0;
            return (float)(((double)i + t) * zoneW);
        }
        accum += dz;
    }
    return screenSpan;
}

- (MTLCoordinate2D)mapScreenToPhysicalCoordinates:(MTLCoordinate2D)screenCoordinates forLayer:(NSUInteger)layerIndex {
    if (layerIndex >= layerCount_) return screenCoordinates;
    const RNVrsLayer *L = &layers_[layerIndex];
    const float px = rn_vrs_screen_to_phys_1d(screenCoordinates.x, (float)screenSize_.width, L->horiz, L->sampleW, (float)L->physW);
    const float py = rn_vrs_screen_to_phys_1d(screenCoordinates.y, (float)screenSize_.height, L->vert, L->sampleH, (float)L->physH);
    return MTLCoordinate2DMake(px, py);
}
- (MTLCoordinate2D)mapPhysicalToScreenCoordinates:(MTLCoordinate2D)physicalCoordinates forLayer:(NSUInteger)layerIndex {
    if (layerIndex >= layerCount_) return physicalCoordinates;
    const RNVrsLayer *L = &layers_[layerIndex];
    const float sx = rn_vrs_phys_to_screen_1d(physicalCoordinates.x, (float)screenSize_.width, L->horiz, L->sampleW, (float)L->physW);
    const float sy = rn_vrs_phys_to_screen_1d(physicalCoordinates.y, (float)screenSize_.height, L->vert, L->sampleH, (float)L->physH);
    return MTLCoordinate2DMake(sx, sy);
}
@end
