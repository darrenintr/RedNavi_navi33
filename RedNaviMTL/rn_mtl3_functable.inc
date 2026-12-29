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

static inline id<MTLBuffer> _Nullable rn_visible_table_buffer(id _Nullable table) {
    return [table isKindOfClass:[RedNaviMTLVisibleFunctionTable class]] ? (id<MTLBuffer>)((RedNaviMTLVisibleFunctionTable *)table)->backingBuffer : nil;
}

@implementation RedNaviMTLVisibleFunctionTable
#define RN_TABLE_EXTRA_WORDS 0u
#include "rn_mtl3_table_methods.inc"
#undef RN_TABLE_EXTRA_WORDS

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
@end
