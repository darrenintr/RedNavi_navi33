// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 3.0–3.2 Residency Sets (MTLResidencySet), Shader Log State (MTLLogState),
// Device Architecture (MTLArchitecture), Function Metadata (MTLFunctionConstant,
// MTLVertexAttribute, MTLAttribute), and Shared Texture Handles (MTLSharedTextureHandle).
// Shared with Metal 4 (RNMetal4ResidencySet aliases RedNaviMTLResidencySet).

static void rn_mtl3_require(BOOL valid, NSString *reason) {
    if (!valid) [NSException raise:NSInvalidArgumentException format:@"%@", reason];
}

// ---------------------------------------------------------------------------------------------------------------------------------------- residency sets (macOS 15.0+)

#if __has_include(<Metal/MTLResidencySet.h>)

API_AVAILABLE(macos(15.0))
@interface RedNaviMTLResidencySet : NSObject <MTLResidencySet>
@property (readonly) id<MTLDevice> device;
@property (readonly) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(NSString *)label capacity:(NSUInteger)capacity;
- (NSArray<id<MTLAllocation>> *)committedAllocations;
- (BOOL)isResident;
@end

static BOOL rn_mtl3_allocation_belongs_to(id<MTLAllocation> allocation, id<MTLDevice> device) {
    if (!allocation || !device) return NO;
    if ([allocation isKindOfClass:[RedNaviMTLBuffer class]] || [allocation isKindOfClass:[RedNaviMTLTexture class]])
        return [(id<MTLResource>)allocation device] == device;
    if ([allocation isKindOfClass:[RedNaviMTLHeap class]])
        return [(id<MTLHeap>)allocation device] == device;
    if ([allocation conformsToProtocol:@protocol(MTLResource)])
        return [(id<MTLResource>)allocation device] == device;
    return NO;
}

@implementation RedNaviMTLResidencySet {
    NSMutableOrderedSet<id<MTLAllocation>> *_pending;
    NSArray<id<MTLAllocation>> *_committed;
    uint64_t _allocatedSize;
    BOOL _resident;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(NSString *)label capacity:(NSUInteger)capacity {
    if ((self = [super init])) {
        _device = device;
        _label = [label copy];
        _pending = [NSMutableOrderedSet orderedSetWithCapacity:MIN(capacity, (NSUInteger)65536)];
        _committed = @[];
    }
    return self;
}
- (NSArray<id<MTLAllocation>> *)allAllocations {
    @synchronized (_device) { return _pending.array; }
}
- (NSArray<id<MTLAllocation>> *)committedAllocations {
    @synchronized (_device) { return _committed; }
}
- (NSUInteger)allocationCount {
    @synchronized (_device) { return _pending.count; }
}
- (uint64_t)allocatedSize {
    @synchronized (_device) { return _allocatedSize; }
}
- (BOOL)isResident {
    @synchronized (_device) { return _resident; }
}
- (BOOL)containsAllocation:(id<MTLAllocation>)allocation {
    if (!allocation) return NO;
    @synchronized (_device) { return [_pending containsObject:allocation]; }
}
- (void)addAllocation:(id<MTLAllocation>)allocation {
    rn_mtl3_require(allocation != nil, @"Allocation must not be nil");
    [self addAllocations:&allocation count:1];
}
- (void)addAllocations:(const id<MTLAllocation> [])allocations count:(NSUInteger)count {
    if (!count) return;
    rn_mtl3_require(allocations != NULL, @"Allocations pointer must not be NULL");
    for (NSUInteger i = 0; i < count; i++)
        rn_mtl3_require(rn_mtl3_allocation_belongs_to(allocations[i], _device), @"Allocation belongs to another device");
    @synchronized (_device) {
        for (NSUInteger i = 0; i < count; i++) [_pending addObject:allocations[i]];
    }
}
- (void)removeAllocation:(id<MTLAllocation>)allocation {
    if (!allocation) return;
    @synchronized (_device) { [_pending removeObject:allocation]; }
}
- (void)removeAllocations:(const id<MTLAllocation> [])allocations count:(NSUInteger)count {
    if (!count || !allocations) return;
    @synchronized (_device) {
        for (NSUInteger i = 0; i < count; i++)
            if (allocations[i]) [_pending removeObject:allocations[i]];
    }
}
- (void)removeAllAllocations {
    @synchronized (_device) { [_pending removeAllObjects]; }
}
- (void)commit {
    @synchronized (_device) {
        _committed = _pending.array;
        uint64_t size = 0;
        for (id<MTLAllocation> allocation in _committed) {
            if (![allocation isKindOfClass:[RedNaviMTLHeap class]] &&
                [allocation respondsToSelector:@selector(heap)]) {
                id<MTLHeap> heap = [(id<MTLResource>)allocation heap];
                if (heap && [_pending containsObject:heap]) continue;
            }
            const uint64_t bytes = allocation.allocatedSize;
            size = bytes > UINT64_MAX - size ? UINT64_MAX : size + bytes;
        }
        _allocatedSize = size;
    }
}
// RADV binds these allocations at creation and keeps their memory bound for
// their lifetime. A set and each submission retain the corresponding objects.
- (void)requestResidency {
    @synchronized (_device) { _resident = YES; }
}
- (void)endResidency {
    @synchronized (_device) { _resident = NO; }
}
@end

API_AVAILABLE(macos(15.0))
static RedNaviMTLResidencySet *rn_mtl3_check_residency_set(id<MTLDevice> device, id<MTLResidencySet> set) {
    rn_mtl3_require([set isKindOfClass:[RedNaviMTLResidencySet class]] && set.device == device,
                    @"Residency set belongs to another device");
    return (RedNaviMTLResidencySet *)set;
}

#endif

// ---------------------------------------------------------------------------------------------------------------------------------------- shader log state (macOS 15.0+)

#if __has_include(<Metal/MTLLogState.h>)

typedef void (^RNLogHandlerBlock)(NSString *subSystem, NSString *category, MTLLogLevel logLevel, NSString *message);

API_AVAILABLE(macos(15.0))
@interface RedNaviMTLLogState : NSObject <MTLLogState> {
@public
    MTLLogLevel level_;
    NSInteger bufferSize_;
    NSMutableArray<RNLogHandlerBlock> *handlers_;
}
- (instancetype)initWithDescriptor:(MTLLogStateDescriptor *)descriptor error:(NSError **)error;
- (void)emitSubSystem:(NSString *)subSystem category:(NSString *)category
                level:(MTLLogLevel)level message:(NSString *)message;
@end

@implementation RedNaviMTLLogState
- (instancetype)initWithDescriptor:(MTLLogStateDescriptor *)descriptor error:(NSError **)error {
    if (error) *error = nil;
    if (!descriptor || descriptor.level < MTLLogLevelUndefined || descriptor.level > MTLLogLevelFault) {
        if (error) *error = [NSError errorWithDomain:MTLLogStateErrorDomain code:MTLLogStateErrorInvalid
                                            userInfo:@{NSLocalizedDescriptionKey: @"Invalid MTLLogStateDescriptor"}];
        return nil;
    }
    if (descriptor.bufferSize < 1024 || descriptor.bufferSize > (1LL << 30)) {
        if (error) *error = [NSError errorWithDomain:MTLLogStateErrorDomain code:MTLLogStateErrorInvalidSize
                                            userInfo:@{NSLocalizedDescriptionKey: @"MTLLogState bufferSize must be between 1024 bytes and 1 GiB"}];
        return nil;
    }
    if ((self = [super init])) {
        level_ = descriptor.level;
        bufferSize_ = descriptor.bufferSize;
        handlers_ = [NSMutableArray new];
    }
    return self;
}
- (void)addLogHandler:(void (^)(NSString *subSystem, NSString *category, MTLLogLevel logLevel, NSString *message))block {
    if (!block) return;
    @synchronized (self) {
        [handlers_ addObject:[block copy]];
    }
}
- (void)emitSubSystem:(NSString *)subSystem category:(NSString *)category
                level:(MTLLogLevel)level message:(NSString *)message {
    if (!message || level < level_) return;
    NSArray<RNLogHandlerBlock> *snapshot;
    @synchronized (self) { snapshot = [handlers_ copy]; }
    if (!snapshot.count) {
        rn_log("[MTLLogState %s/%s L%ld] %s",
               subSystem ? subSystem.UTF8String : "-",
               category ? category.UTF8String : "-",
               (long)level, message.UTF8String);
        return;
    }
    for (RNLogHandlerBlock handler in snapshot) handler(subSystem, category, level, message);
}
@end

#endif

// ---------------------------------------------------------------------------------------------------------------------------------------- MTLArchitecture (macOS 14.0+)

static id rn_mtl3_architecture_for_device(id<MTLDevice> dev) {
    (void)dev;
    static id arch;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class base = objc_getClass("MTLArchitecture");
        if (!base) return;
        const rn_vk_probe_info *p = rn_vk_probe_shared();
        NSString *archName = @"rednavi_amdgpu";
        if (p && p->device_name[0]) {
            if (strstr(p->device_name, "NAVI33") || strstr(p->device_name, "7600"))
                archName = @"rednavi_amdgpu_gfx1102";
            else if (strstr(p->device_name, "NAVI32") || strstr(p->device_name, "7800"))
                archName = @"rednavi_amdgpu_gfx1101";
            else if (strstr(p->device_name, "SwiftShader"))
                archName = @"rednavi_swiftshader";
        }
        Class sub = objc_getClass("RedNaviMTLArchitecture");
        if (!sub) {
            sub = objc_allocateClassPair(base, "RedNaviMTLArchitecture", 0);
            if (sub) {
                static char nameKey;
                class_addMethod(sub, @selector(name), imp_implementationWithBlock(^NSString *(id self) {
                    return objc_getAssociatedObject(self, &nameKey) ?: @"rednavi_amdgpu";
                }), "@16@0:8");
                class_addMethod(sub, @selector(copyWithZone:), imp_implementationWithBlock(^id(id self, NSZone *z) {
                    (void)z;
                    return self;
                }), "@24@0:8^{_NSZone=}16");
                objc_registerClassPair(sub);
                id inst = [[sub alloc] init];
                if (inst) objc_setAssociatedObject(inst, &nameKey, archName, OBJC_ASSOCIATION_COPY_NONATOMIC);
                arch = inst;
                return;
            }
        }
        if (sub) arch = [[sub alloc] init];
    });
    return arch;
}

// ---------------------------------------------------------------------------------------------------------------------------------------- function reflection metadata

@interface RedNaviMTLFunctionConstant : MTLFunctionConstant {
@public
    NSString *name_;
    MTLDataType type_;
    NSUInteger index_;
    BOOL required_;
}
@end
@implementation RedNaviMTLFunctionConstant
- (NSString *)name { return name_; }
- (MTLDataType)type { return type_; }
- (NSUInteger)index { return index_; }
- (BOOL)required { return required_; }
@end

@interface RedNaviMTLVertexAttribute : MTLVertexAttribute {
@public
    NSString *name_;
    NSUInteger index_;
    MTLDataType type_;
    BOOL active_;
    BOOL patchData_;
    BOOL patchControlPointData_;
}
@end
@implementation RedNaviMTLVertexAttribute
- (NSString *)name { return name_; }
- (NSUInteger)attributeIndex { return index_; }
- (MTLDataType)attributeType { return type_; }
- (BOOL)isActive { return active_; }
- (BOOL)isPatchData { return patchData_; }
- (BOOL)isPatchControlPointData { return patchControlPointData_; }
@end

@interface RedNaviMTLAttribute : MTLAttribute {
@public
    NSString *name_;
    NSUInteger index_;
    MTLDataType type_;
    BOOL active_;
    BOOL patchData_;
    BOOL patchControlPointData_;
}
@end
@implementation RedNaviMTLAttribute
- (NSString *)name { return name_; }
- (NSUInteger)attributeIndex { return index_; }
- (MTLDataType)attributeType { return type_; }
- (BOOL)isActive { return active_; }
- (BOOL)isPatchData { return patchData_; }
- (BOOL)isPatchControlPointData { return patchControlPointData_; }
@end

// ---------------------------------------------------------------------------------------------------------------------------------------- shared texture handles (IOSurface-backed)

static uint32_t rn_iosurface_pixel_format_of(MTLPixelFormat pf) {
    switch (pf) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB: return 'BGRA';
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB: return 'RGBA';
    case MTLPixelFormatRGBA16Float:     return 'RGhA';
    case MTLPixelFormatRGB10A2Unorm:    return 'R10k';
    case MTLPixelFormatBGR10A2Unorm:    return 'l10r';
    case MTLPixelFormatR8Unorm:         return 'L008';
    case MTLPixelFormatRG8Unorm:        return '2C08';
    case MTLPixelFormatR16Unorm:        return 'L016';
    case MTLPixelFormatRG16Unorm:       return '2C16';
    case MTLPixelFormatR16Float:        return 'L00h';
    case MTLPixelFormatRG16Float:       return '2C0h';
    case MTLPixelFormatR32Float:        return 'L00f';
    default: return 0;
    }
}

@interface RedNaviMTLSharedTextureHandle : MTLSharedTextureHandle <NSSecureCoding> {
@public
    id<MTLDevice> dev_;
    NSString *label_;
    IOSurfaceRef surf_;
    MTLPixelFormat pixelFormat_;
    MTLTextureType textureType_;
    NSUInteger width_, height_;
    MTLTextureUsage usage_;
    MTLStorageMode storageMode_;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device surface:(IOSurfaceRef)surface
                   pixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt
                         width:(NSUInteger)w height:(NSUInteger)h
                         usage:(MTLTextureUsage)u storageMode:(MTLStorageMode)sm
                         label:(NSString *)label;
@end

@implementation RedNaviMTLSharedTextureHandle
+ (BOOL)supportsSecureCoding { return YES; }
- (instancetype)initWithDevice:(id<MTLDevice>)device surface:(IOSurfaceRef)surface
                   pixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt
                         width:(NSUInteger)w height:(NSUInteger)h
                         usage:(MTLTextureUsage)u storageMode:(MTLStorageMode)sm
                         label:(NSString *)label {
    if (!surface) return nil;
    if ((self = [super init])) {
        dev_ = device;
        surf_ = (IOSurfaceRef)CFRetain(surface);
        pixelFormat_ = pf;
        textureType_ = tt;
        width_ = w;
        height_ = h;
        usage_ = u;
        storageMode_ = sm;
        label_ = [label copy];
    }
    return self;
}
- (void)dealloc {
    if (surf_) { CFRelease(surf_); surf_ = NULL; }
}
- (id<MTLDevice>)device { return dev_; }
- (NSString *)label { return label_; }
- (IOSurfaceRef)ioSurface { return surf_; }
- (void)encodeWithCoder:(NSCoder *)coder {
    if (surf_) {
        [coder encodeInt64:(int64_t)IOSurfaceGetID(surf_) forKey:@"rn_surf_id"];
        if ([coder isKindOfClass:[NSXPCCoder class]]) {
            xpc_object_t xpcSurf = IOSurfaceCreateXPCObject(surf_);
            if (xpcSurf) [(NSXPCCoder *)coder encodeXPCObject:xpcSurf forKey:@"rn_surf_xpc"];
        }
    }
    [coder encodeInteger:(NSInteger)pixelFormat_ forKey:@"rn_pf"];
    [coder encodeInteger:(NSInteger)textureType_ forKey:@"rn_tt"];
    [coder encodeInteger:(NSInteger)width_ forKey:@"rn_w"];
    [coder encodeInteger:(NSInteger)height_ forKey:@"rn_h"];
    [coder encodeInteger:(NSInteger)usage_ forKey:@"rn_usage"];
    [coder encodeInteger:(NSInteger)storageMode_ forKey:@"rn_sm"];
    if (label_) [coder encodeObject:label_ forKey:@"rn_label"];
}
- (instancetype)initWithCoder:(NSCoder *)coder {
    if ((self = [super init])) {
        if ([coder isKindOfClass:[NSXPCCoder class]]) {
            xpc_object_t xpcSurf = [(NSXPCCoder *)coder decodeXPCObjectForKey:@"rn_surf_xpc"];
            if (xpcSurf) surf_ = IOSurfaceLookupFromXPCObject(xpcSurf);
        }
        if (!surf_) {
            const uint32_t sid = (uint32_t)[coder decodeInt64ForKey:@"rn_surf_id"];
            if (sid) surf_ = IOSurfaceLookup((IOSurfaceID)sid);
        }
        pixelFormat_ = (MTLPixelFormat)[coder decodeIntegerForKey:@"rn_pf"];
        textureType_ = (MTLTextureType)[coder decodeIntegerForKey:@"rn_tt"];
        width_ = (NSUInteger)[coder decodeIntegerForKey:@"rn_w"];
        height_ = (NSUInteger)[coder decodeIntegerForKey:@"rn_h"];
        usage_ = (MTLTextureUsage)[coder decodeIntegerForKey:@"rn_usage"];
        storageMode_ = (MTLStorageMode)[coder decodeIntegerForKey:@"rn_sm"];
        label_ = [coder decodeObjectOfClass:[NSString class] forKey:@"rn_label"];
    }
    return self;
}
@end

static RedNaviMTLTexture *rn_mtl3_new_shared_texture(id<MTLDevice> dev, MTLTextureDescriptor *desc) {
    if (!desc || desc.textureType != MTLTextureType2D || desc.sampleCount != 1 ||
        desc.mipmapLevelCount != 1 || desc.arrayLength != 1 || desc.depth != 1 ||
        !desc.width || !desc.height) {
        rn_log("newSharedTextureWithDescriptor: requires single-sample single-level 2D texture");
        return nil;
    }
    const int vkFmt = rn_vk_format_of(desc.pixelFormat);
    if (!vkFmt || rn_vk_format_block_dim(vkFmt) != 1 || rn_depth_format_of(desc.pixelFormat) != 0) {
        rn_log("newSharedTextureWithDescriptor: unsupported pixel format %lu", (unsigned long)desc.pixelFormat);
        return nil;
    }
    const unsigned bpp = rn_vk_format_texel_bytes(vkFmt);
    if (!bpp) return nil;
    uint64_t rawRow = 0;
    if (__builtin_mul_overflow((uint64_t)desc.width, (uint64_t)bpp, &rawRow)) return nil;
    uint64_t bpr = (rawRow + 15ull) & ~15ull;
    uint64_t allocSz = 0;
    if (bpr < rawRow || __builtin_mul_overflow(bpr, (uint64_t)desc.height, &allocSz) || !allocSz) return nil;
    NSMutableDictionary *props = [@{
        (id)kIOSurfaceWidth: @(desc.width),
        (id)kIOSurfaceHeight: @(desc.height),
        (id)kIOSurfaceBytesPerElement: @(bpp),
        (id)kIOSurfaceBytesPerRow: @(bpr),
        (id)kIOSurfaceAllocSize: @(allocSz),
    } mutableCopy];
    const uint32_t fourcc = rn_iosurface_pixel_format_of(desc.pixelFormat);
    if (fourcc) props[(id)kIOSurfacePixelFormat] = @(fourcc);
    IOSurfaceRef io = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!io) { rn_log("newSharedTextureWithDescriptor: IOSurfaceCreate failed"); return nil; }
    RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:desc iosurface:io plane:0];
    CFRelease(io);
    if (t) t->shareable_ = YES;
    return t;
}

static RedNaviMTLTexture *rn_mtl3_new_shared_texture_from_handle(id<MTLDevice> dev, MTLSharedTextureHandle *handle) {
    if (!handle) return nil;
    if ([handle isKindOfClass:[RedNaviMTLSharedTextureHandle class]]) {
        RedNaviMTLSharedTextureHandle *h = (RedNaviMTLSharedTextureHandle *)handle;
        if (h->dev_ && h->dev_ != dev) return nil;
        if (!h->surf_) return nil;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:h->pixelFormat_
                                                                                        width:h->width_
                                                                                       height:h->height_
                                                                                    mipmapped:NO];
        desc.textureType = h->textureType_;
        desc.usage = h->usage_;
        desc.storageMode = h->storageMode_;
        RedNaviMTLTexture *t = [[RedNaviMTLTexture alloc] initWithDevice:dev descriptor:desc iosurface:h->surf_ plane:0];
        if (t) {
            t->shareable_ = YES;
            if (h->label_) t->label_ = [h->label_ copy];
        }
        return t;
    }
    return nil;
}
