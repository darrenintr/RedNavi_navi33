// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

@interface RNMetal4TextureViewPool : NSObject <MTLTextureViewPool> {
@public
    NSMutableDictionary<NSNumber *, RedNaviMTLTexture *> *views;
}
@property (readonly) id<MTLDevice> device;
@property (readonly, nonatomic) MTLResourceID baseResourceID;
@property (readonly, nonatomic) NSUInteger resourceViewCount;
@property (nullable, readonly, nonatomic) NSString *label;
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count label:(nullable NSString *)label;
@end

@implementation RNMetal4TextureViewPool
- (nullable instancetype)initWithDevice:(id<MTLDevice>)device count:(NSUInteger)count label:(nullable NSString *)label {
    if ((self = [super init])) {
        // The Apple7 baseline supports 128 million entries per pool.
        if (count > 128000000) return nil;
        const uint64_t base = rn_mtl4_reserve_resource_ids(count);
        if (!base) return nil;
        _device = device;
        _baseResourceID = (MTLResourceID){base};
        _resourceViewCount = count;
        _label = [label copy];
        views = [NSMutableDictionary new];
        @synchronized (device) {
            RNMetal4AddressSpace *space = rn_mtl4_address_space(device);
            [space->viewPoolBases addIndex:base];
            [space->viewPools setObject:self forKey:@(base)];
        }
    }
    return self;
}
- (void)dealloc {
    if (!_baseResourceID._impl) return;
    @synchronized (_device) {
        RNMetal4AddressSpace *space = objc_getAssociatedObject(_device, &rn_mtl4_address_space_key);
        [space->viewPoolBases removeIndex:_baseResourceID._impl];
        [space->viewPools removeObjectForKey:@(_baseResourceID._impl)];
    }
}
- (MTLResourceID)storeView:(RedNaviMTLTexture *)texture atIndex:(NSUInteger)index {
    @synchronized (_device) { views[@(index)] = texture; }
    return (MTLResourceID){_baseResourceID._impl + index};
}
- (MTLResourceID)setTextureView:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    rn_mtl4_require(index < _resourceViewCount, @"Texture view index is outside the pool");
    rn_mtl4_require([texture isKindOfClass:[RedNaviMTLTexture class]] && texture.device == _device,
                    @"Texture belongs to another device");
    return [self storeView:(RedNaviMTLTexture *)texture atIndex:index];
}
- (MTLResourceID)setTextureView:(id<MTLTexture>)texture descriptor:(MTLTextureViewDescriptor *)descriptor atIndex:(NSUInteger)index {
    rn_mtl4_require(index < _resourceViewCount, @"Texture view index is outside the pool");
    rn_mtl4_require([texture isKindOfClass:[RedNaviMTLTexture class]] && texture.device == _device,
                    @"Texture belongs to another device");
    rn_mtl4_require(descriptor != nil, @"Texture view requires a descriptor");
    const MTLTextureSwizzleChannels swizzle = descriptor.swizzle;
    RedNaviMTLTexture *view = [(RedNaviMTLTexture *)texture viewWithPixelFormat:descriptor.pixelFormat
        type:descriptor.textureType levels:descriptor.levelRange slices:descriptor.sliceRange swizzle:&swizzle];
    rn_mtl4_require(view != nil, @"Unsupported texture view");
    return [self storeView:view atIndex:index];
}
- (MTLResourceID)setTextureViewFromBuffer:(id<MTLBuffer>)buffer descriptor:(MTLTextureDescriptor *)descriptor
                                   offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow atIndex:(NSUInteger)index {
    rn_mtl4_require(index < _resourceViewCount, @"Texture view index is outside the pool");
    rn_mtl4_require([buffer isKindOfClass:[RedNaviMTLBuffer class]] && buffer.device == _device &&
                    !buffer.isAliasable && !((RedNaviMTLBuffer *)buffer)->userGone,
                    @"Texture view needs a live buffer on this device");
    rn_mtl4_require(descriptor && descriptor.textureType == MTLTextureTypeTextureBuffer,
                    @"Buffer-backed pool views require a texture-buffer descriptor");
    RedNaviMTLTexture *view = (RedNaviMTLTexture *)[buffer newTextureWithDescriptor:descriptor offset:offset bytesPerRow:bytesPerRow];
    rn_mtl4_require(view != nil, @"Texture buffer view has an unsupported format, alignment or range");
    return [self storeView:view atIndex:index];
}
- (MTLResourceID)copyResourceViewsFromPool:(id<MTLResourceViewPool>)sourcePool sourceRange:(NSRange)sourceRange
                          destinationIndex:(NSUInteger)destinationIndex {
    rn_mtl4_require([sourcePool isKindOfClass:[RNMetal4TextureViewPool class]] && sourcePool.device == _device,
                    @"Texture view pool belongs to another device");
    rn_mtl4_require(sourceRange.location <= sourcePool.resourceViewCount &&
                    sourceRange.length <= sourcePool.resourceViewCount - sourceRange.location &&
                    destinationIndex < _resourceViewCount && sourceRange.length <= _resourceViewCount - destinationIndex,
                    @"Texture view copy range is outside the pools");
    RNMetal4TextureViewPool *source = (RNMetal4TextureViewPool *)sourcePool;
    @synchronized (_device) {
        NSMutableDictionary<NSNumber *, RedNaviMTLTexture *> *snapshot = [NSMutableDictionary new];
        if (sourceRange.length <= source->views.count) {
            for (NSUInteger i = 0; i < sourceRange.length; i++) {
                RedNaviMTLTexture *tex = source->views[@(sourceRange.location + i)];
                if (tex) snapshot[@(destinationIndex + i)] = tex;
            }
        } else {
            for (NSNumber *index in source->views) {
                const NSUInteger sourceIndex = index.unsignedIntegerValue;
                if (NSLocationInRange(sourceIndex, sourceRange))
                    snapshot[@(destinationIndex + (sourceIndex - sourceRange.location))] = source->views[index];
            }
        }
        if (sourceRange.length <= views.count) {
            for (NSUInteger i = 0; i < sourceRange.length; i++)
                [views removeObjectForKey:@(destinationIndex + i)];
        } else {
            const NSRange destinationRange = NSMakeRange(destinationIndex, sourceRange.length);
            for (NSNumber *index in views.allKeys)
                if (NSLocationInRange(index.unsignedIntegerValue, destinationRange)) [views removeObjectForKey:index];
        }
        [views addEntriesFromDictionary:snapshot];
    }
    return (MTLResourceID){_baseResourceID._impl + destinationIndex};
}
@end

// The device lock protects both the range lookup and the view slot.
static RedNaviMTLTexture * _Nullable rn_mtl4_lookup_texture(id<MTLDevice> device, MTLResourceID identifier, BOOL * _Nullable known) {
    if (known) *known = NO;
    if (!identifier._impl || identifier._impl >= NSNotFound) return nil;
    RNMetal4AddressSpace *space = objc_getAssociatedObject(device, &rn_mtl4_address_space_key);
    if (!space) return nil;
    id resource = [space->resources objectForKey:@(identifier._impl)];
    if ([resource isKindOfClass:[RedNaviMTLTexture class]]) {
        if (known) *known = YES;
        return resource;
    }
    const NSUInteger base = [space->viewPoolBases indexLessThanOrEqualToIndex:identifier._impl];
    if (base == NSNotFound) return nil;
    RNMetal4TextureViewPool *pool = [space->viewPools objectForKey:@(base)];
    const NSUInteger index = identifier._impl - base;
    if (!pool || index >= pool.resourceViewCount) return nil;
    if (known) *known = YES;
    return pool->views[@(index)];
}

NS_ASSUME_NONNULL_END
