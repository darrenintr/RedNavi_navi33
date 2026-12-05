// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Metal 2/3 visible function handles and visible function tables.
// Backing buffer layout matches metal2vulkan::bind::table::FunctionTableWords:
//   word[0]     = 1 (bound marker; zero buffer = null table)
//   word[1]     = functionCount
//   word[2 + i] = 0 (null), 1 (reserved opaque triangle), or FunctionHandle word (2 + k)

@interface RedNaviMTLFunctionHandle : NSObject <MTLFunctionHandle> {
@public
    id<MTLDevice> dev;
    MTLFunctionType fnType;
    NSString *fnName;
    uint32_t handleWord;
    // Identity metadata for matching against pipeline queries
    NSString *specializedName;
    uint8_t bitcodeSha256[CC_SHA256_DIGEST_LENGTH];
}
- (instancetype)initWithDevice:(id<MTLDevice>)d name:(NSString *)n specializedName:(NSString *)sn
                          type:(MTLFunctionType)t word:(uint32_t)w sha256:(const uint8_t *)sha;
@end

@implementation RedNaviMTLFunctionHandle
- (instancetype)initWithDevice:(id<MTLDevice>)d name:(NSString *)n specializedName:(NSString *)sn
                          type:(MTLFunctionType)t word:(uint32_t)w sha256:(const uint8_t *)sha {
    if (!(self = [super init])) return nil;
    dev = d;
    fnName = [n copy];
    specializedName = [sn copy];
    fnType = t;
    handleWord = w;
    if (sha) memcpy(bitcodeSha256, sha, CC_SHA256_DIGEST_LENGTH);
    return self;
}
- (MTLFunctionType)functionType { return fnType; }
- (NSString *)name { return specializedName.length ? specializedName : fnName; }
- (id<MTLDevice>)device { return dev; }
@end

@interface RedNaviMTLVisibleFunctionTable : NSObject <MTLVisibleFunctionTable> {
@public
    id<MTLDevice> dev;
    NSString *label_;
    NSUInteger functionCount;
    RedNaviMTLBuffer *backingBuffer;
    NSMutableData *hostWords;           // fallback when Vulkan device is absent (host unit tests)
    uint32_t heapTableId;               // Set 2 binding 70 FunctionTableDirectory handle ID
    os_unfair_lock lock;
    BOOL aliasable;
}
- (instancetype)initWithDevice:(id<MTLDevice>)d functionCount:(NSUInteger)count;
- (const uint32_t *)tableWords;
- (NSUInteger)tableWordCount;
@end

@implementation RedNaviMTLVisibleFunctionTable
- (instancetype)initWithDevice:(id<MTLDevice>)d functionCount:(NSUInteger)count {
    if (count > (UINT32_MAX - 2u) / 4u) return nil;
    if (!(self = [super init])) return nil;
    dev = d;
    functionCount = count;
    lock = OS_UNFAIR_LOCK_INIT;
    const NSUInteger wordCount = 2 + count;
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
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
    if (index >= functionCount) return;
    uint32_t word = 0;
    if ([function isKindOfClass:[RedNaviMTLFunctionHandle class]])
        word = ((RedNaviMTLFunctionHandle *)function)->handleWord;
    os_unfair_lock_lock(&lock);
    uint32_t *w = backingBuffer ? (uint32_t *)backingBuffer.contents : (uint32_t *)hostWords.mutableBytes;
    if (w) w[2 + index] = word;
    os_unfair_lock_unlock(&lock);
}
- (void)setFunctions:(const id<MTLFunctionHandle> __unsafe_unretained [])functions withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFunction:(functions ? functions[i] : nil) atIndex:range.location + i];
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
