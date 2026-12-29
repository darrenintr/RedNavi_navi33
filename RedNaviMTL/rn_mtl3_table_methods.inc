// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Included in both table implementations. Keep the concrete classes' ivars
// in place so their Objective-C offsets and exported symbols stay unchanged.
- (instancetype)initWithDevice:(id<MTLDevice>)d functionCount:(NSUInteger)count {
    if (count > (UINT32_MAX - 2u) / 4u) return nil;
    if (!(self = [super init])) return nil;
    dev = d;
    functionCount = count;
    lock = OS_UNFAIR_LOCK_INIT;
    const NSUInteger byteLen = MAX(16u, (2 + count + RN_TABLE_EXTRA_WORDS) * sizeof(uint32_t));
    rn_vk *vk = rn_vk_shared();
    uint32_t *words;
    if (vk) {
        backingBuffer = [[RedNaviMTLBuffer alloc] initWithDevice:d length:byteLen options:MTLResourceStorageModeShared];
        if (!backingBuffer) return nil;
        words = backingBuffer.contents;
        if (words) memset(words, 0, byteLen);
    } else {
        hostWords = [NSMutableData dataWithLength:byteLen];
        words = hostWords.mutableBytes;
    }
    if (words) {
        words[0] = 1u;
        words[1] = (uint32_t)count;
    }
    if (vk) heapTableId = rn_vk_heap_register_func_table(vk, backingBuffer->b);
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
