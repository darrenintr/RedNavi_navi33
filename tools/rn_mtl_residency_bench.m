// SPDX-License-Identifier: BSD-3-Clause
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#if __has_include(<Metal/MTLResidencySet.h>)
static int cmp_time(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

API_AVAILABLE(macos(15.0))
static int measure(id<MTLDevice> device, unsigned resources) {
    enum { Warmup = 8, Frames = 101, Bytes = 256 };
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> output = [device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
    if (!queue || !output.contents) return 1;
    NSMutableArray<id<MTLBuffer>> *pool = [NSMutableArray arrayWithCapacity:resources];
    MTLResidencySetDescriptor *desc = [MTLResidencySetDescriptor new];
    desc.initialCapacity = resources;
    NSError *error = nil;
    id<MTLResidencySet> set = [device newResidencySetWithDescriptor:desc error:&error];
    if (!set) {
        fprintf(stderr, "residency set unavailable: %s\n", error.description.UTF8String ?: "unsupported");
        return 1;
    }
    for (unsigned i = 0; i < resources; i++) @autoreleasepool {
        id<MTLBuffer> buffer = [device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
        if (!buffer) return 1;
        [pool addObject:buffer];
        [set addAllocation:buffer];
    }
    [set commit];
    if (set.allocationCount != resources || ![set containsAllocation:pool.firstObject] ||
        ![set containsAllocation:pool.lastObject] || set.allocatedSize < (uint64_t)Bytes * resources) {
        fprintf(stderr, "residency: not all %u allocations were committed\n", resources);
        return 1;
    }
    [queue addResidencySet:set];
    uint64_t submit[Frames], total[Frames];
    for (unsigned f = 0; f < Warmup + Frames; f++) @autoreleasepool {
        id<MTLBuffer> src = pool[(f * 97u) % resources];
        const uint8_t value = (uint8_t)(1 + f);
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        if (!blit) return 1;
        [blit fillBuffer:src range:NSMakeRange(0, Bytes) value:value];
        [blit copyFromBuffer:src sourceOffset:0 toBuffer:output destinationOffset:0 size:Bytes];
        [blit endEncoding];
        [cb commit];
        const uint64_t committed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [cb waitUntilCompleted];
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (cb.status != MTLCommandBufferStatusCompleted) return 1;
        const uint8_t *result = output.contents;
        for (unsigned i = 0; i < Bytes; i++) if (result[i] != value) {
            fprintf(stderr, "residency: frame %u byte %u differs\n", f, i);
            return 1;
        }
        if (f >= Warmup) { submit[f - Warmup] = committed - start; total[f - Warmup] = end - start; }
    }
    qsort(submit, Frames, sizeof(*submit), cmp_time);
    qsort(total, Frames, sizeof(*total), cmp_time);
    printf("residency %u allocations, %u frames: encode+commit p50/p95 %.2f/%.2f us; "
           "through completion p50/p95 %.2f/%.2f us; bytes PASS\n", resources, Frames,
           submit[50] / 1e3, submit[95] / 1e3, total[50] / 1e3, total[95] / 1e3);
    return 0;
}
#endif

int rn_mtl_residency_bench(id<MTLDevice> device) {
#if __has_include(<Metal/MTLResidencySet.h>)
    if (@available(macOS 15.0, *)) {
        if (!device) return 1;
        const unsigned sizes[] = {1, 1024, 8192, 32768};
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(*sizes); i++) @autoreleasepool {
            if (measure(device, sizes[i])) return 1;
        }
        return 0;
    }
#endif
    fprintf(stderr, "residency benchmark requires Metal residency sets\n");
    return 2;
}
