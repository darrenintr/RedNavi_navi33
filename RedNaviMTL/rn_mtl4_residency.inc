// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

NS_ASSUME_NONNULL_BEGIN

@interface RNMetal4ResidencySet : NSObject <MTLResidencySet>
@property (readonly) id<MTLDevice> device;
@property (readonly, nullable) NSString *label;
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label capacity:(NSUInteger)capacity;
- (NSArray<id<MTLAllocation>> *)committedAllocations;
@end

static BOOL rn_mtl4_allocation_belongs_to(id<MTLAllocation> allocation, id<MTLDevice> device) {
    if ([allocation isKindOfClass:[RedNaviMTLBuffer class]] || [allocation isKindOfClass:[RedNaviMTLTexture class]])
        return [(id<MTLResource>)allocation device] == device;
    return [allocation isKindOfClass:[RedNaviMTLHeap class]] && [(id<MTLHeap>)allocation device] == device;
}

@implementation RNMetal4ResidencySet {
    NSMutableOrderedSet<id<MTLAllocation>> *_pending;
    NSArray<id<MTLAllocation>> *_committed;
    uint64_t _allocatedSize;
}
- (instancetype)initWithDevice:(id<MTLDevice>)device label:(nullable NSString *)label capacity:(NSUInteger)capacity {
    if ((self = [super init])) {
        _device = device;
        _label = [label copy];
        _pending = [NSMutableOrderedSet orderedSetWithCapacity:capacity];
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
- (BOOL)containsAllocation:(id<MTLAllocation>)allocation {
    @synchronized (_device) { return [_pending containsObject:allocation]; }
}
- (void)addAllocation:(id<MTLAllocation>)allocation {
    [self addAllocations:&allocation count:1];
}
- (void)addAllocations:(const id<MTLAllocation> _Nonnull [_Nonnull])allocations count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; i++)
        rn_mtl4_require(rn_mtl4_allocation_belongs_to(allocations[i], _device), @"Allocation belongs to another device");
    @synchronized (_device) {
        for (NSUInteger i = 0; i < count; i++) [_pending addObject:allocations[i]];
    }
}
- (void)removeAllocation:(id<MTLAllocation>)allocation {
    @synchronized (_device) { [_pending removeObject:allocation]; }
}
- (void)removeAllocations:(const id<MTLAllocation> _Nonnull [_Nonnull])allocations count:(NSUInteger)count {
    @synchronized (_device) {
        for (NSUInteger i = 0; i < count; i++) [_pending removeObject:allocations[i]];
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
            if (![allocation isKindOfClass:[RedNaviMTLHeap class]]) {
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
- (void)requestResidency {}
- (void)endResidency {}
@end

static RNMetal4ResidencySet *rn_mtl4_check_residency_set(id<MTLDevice> device, id<MTLResidencySet> set) {
    rn_mtl4_require([set isKindOfClass:[RNMetal4ResidencySet class]] && set.device == device,
                    @"Residency set belongs to another device");
    return (RNMetal4ResidencySet *)set;
}

NS_ASSUME_NONNULL_END
