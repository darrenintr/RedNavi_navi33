// SPDX-License-Identifier: BSD-3-Clause
// Run the same client against two offscreen bundles. Initialization, guard
// writes and validation of the entire mapping are outside the timed interval.
#include "rn_mtl_perf.h"
#include <sys/mman.h>

enum { HostSource = 1, HostDestination = 2, BothHosts = 3, Warmup = 4, Samples = 51 };
typedef enum { BufferCopy, ImageRoundTrip, ShuffledCopy, LinearRead, IndirectRead } CopyKind;
typedef struct {
    const char *name;
    unsigned mode, count;
    size_t length, bytes, gap;
    CopyKind kind;
} CopyCase;

static unsigned source_index(CopyCase c, unsigned i) {
    return c.kind == ShuffledCopy ? (i * 113) % c.count : i;
}

static id<MTLBuffer> make_buffer(id<MTLDevice> device, size_t length, BOOL host) {
    if (!host) return [device newBufferWithLength:length options:MTLResourceStorageModeShared];
    void *pages = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (pages == MAP_FAILED) return nil;
    memset(pages, 0x61, length);
    id<MTLBuffer> b = [device newBufferWithBytesNoCopy:pages length:length options:MTLResourceStorageModeShared
        deallocator:^(void *ptr, NSUInteger n) { munmap(ptr, n); }];
    if (!b) munmap(pages, length);
    return b.contents == pages ? b : nil;
}

static int measure(id<MTLCommandQueue> queue, CopyCase c) {
    const BOOL indirect = c.kind == IndirectRead;
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> source = make_buffer(queue.device, c.length, c.mode & HostSource);
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> dest = indirect ? source : make_buffer(queue.device, c.length, c.mode & HostDestination);
    // A live but unbound mirror must not make an unrelated command copy it.
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> idle = c.mode ? nil : make_buffer(queue.device, c.length, YES);
    NSMutableData *reference = [NSMutableData dataWithLength:c.length];
    uint8_t *src = source.contents, *dst = dest.contents, *expected = reference.mutableBytes;
    const size_t pitch = c.bytes + c.gap, base = c.bytes == c.length ? 0 : c.kind == LinearRead ? 4096 : 4240;
    const size_t out = base ? base - 16 : 0;
    if (!src || !dst || !expected || (!c.mode && !idle) || base + pitch * c.count > c.length) return 1;
    const MTLSize size = MTLSizeMake(c.bytes / 4, c.count, 1);
    id<MTLTexture> texture = nil;
    id<MTLIndirectCommandBuffer> slots = nil;
    if (indirect) {
        // Empty slots isolate range resolution from shader and dispatch costs.
        MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
        desc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        desc.inheritBuffers = desc.inheritPipelineState = YES;
        slots = [queue.device newIndirectCommandBufferWithDescriptor:desc maxCommandCount:4 options:0];
        if (!slots || c.bytes != sizeof(MTLIndirectCommandBufferExecutionRange)) return 1;
    } else if (c.kind == ImageRoundTrip || c.kind == LinearRead) {
        const BOOL linear = c.kind == LinearRead;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:linear ? 1920 : size.width height:linear ? 1080 : size.height mipmapped:NO];
        texture = linear ? [source newTextureWithDescriptor:desc offset:base bytesPerRow:pitch] :
                           [queue.device newTextureWithDescriptor:desc];
        if (!texture) return 1;
    }
    for (size_t i = 0; i < c.length; i++) src[i] = (uint8_t)(i * 19 + (i >> 11));
    for (int k = -Warmup; k < Samples; k++) {
        memset(dst, 0x80 + k, c.length);
        memset(expected, 0x80 + k, c.length);
        for (unsigned i = 0; i < c.count; i++) {
            uint8_t *row = src + base + source_index(c, i) * pitch;
            if (indirect) {
                const MTLIndirectCommandBufferExecutionRange range = {(i + k + Warmup) % 4, 1};
                memcpy(row, &range, sizeof(range));
                memcpy(expected + base + i * pitch, &range, sizeof(range));
                continue;
            }
            row[0] = (uint8_t)(k + i);
            row[c.bytes - 1] = (uint8_t)(k + i + 21);
            memcpy(expected + out + i * pitch, row, c.bytes);
        }
        uint64_t encoded, committed, done;
        const uint64_t monoStart = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            if (indirect) {
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                if (!enc) return 1;
                for (unsigned i = 0; i < c.count; i++)
                    [enc executeCommandsInBuffer:slots indirectBuffer:source indirectBufferOffset:base + i * pitch];
                [enc endEncoding];
            } else {
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                if (texture) {
                    if (c.kind == ImageRoundTrip)
                        [blit copyFromBuffer:source sourceOffset:base sourceBytesPerRow:pitch sourceBytesPerImage:0 sourceSize:size
                                   toTexture:texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:size
                                 toBuffer:dest destinationOffset:out destinationBytesPerRow:pitch destinationBytesPerImage:0];
                } else for (unsigned i = 0; i < c.count; i++) {
                    [blit copyFromBuffer:source sourceOffset:base + source_index(c, i) * pitch
                                toBuffer:dest destinationOffset:out + i * pitch size:c.bytes];
                }
                [blit endEncoding];
            }
            encoded = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            [cb commit];
            committed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            [cb waitUntilCompleted];
            done = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (cb.status != MTLCommandBufferStatusCompleted) return 1;
        }
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        const uint64_t monoEnd = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (memcmp(dst, expected, c.length)) return 1;
        if (k >= 0) printf("rn_nocopy_sample case=%s sample=%d encode_ns=%llu complete_ns=%llu release_ns=%llu"
                           " commit_ns=%llu start_ns=%llu end_ns=%llu\n",
                           c.name, k, encoded - start, done - start, end - start, committed - start, monoStart, monoEnd);
    }
    return 0;
}

int rn_mtl_nocopy_bench(id<MTLDevice> device) {
    if (!rn_perf_device_ok(device)) return 2;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) return 1;
    const size_t big = 4u << 20;
    const CopyCase cases[] = {
        {"unrelated", 0, 1, big, 4096}, {"read4k", HostSource, 1, big, 4096},
        {"write4k", HostDestination, 1, big, 4096}, {"both4k", BothHosts, 1, big, 4096},
        {"adjacent", BothHosts, 1024, big, 16}, {"gapped", BothHosts, 1024, big, 16, 16},
        {"shuffled", BothHosts, 1024, big, 16, 16, ShuffledCopy},
        {"image4k", BothHosts, 8, big, 512, 256, ImageRoundTrip},
        {"image1080", BothHosts, 1080, 2 * big, 7680, 0, ImageRoundTrip},
        {"padded1080", BothHosts, 1080, 2 * big, 7680, 64, ImageRoundTrip},
        {"linear4k", BothHosts, 8, 2 * big, 512, 7744 - 512, LinearRead},
        {"linear1080", BothHosts, 1080, 2 * big, 7680, 64, LinearRead},
        {"icb_shared", 0, 16, 65536, 8, 56, IndirectRead},
        {"icb_nocopy", HostSource, 16, 65536, 8, 56, IndirectRead},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) @autoreleasepool {
        if (measure(queue, cases[i])) {
            fprintf(stderr, "No-copy transfer failed: %s\n", cases[i].name);
            return 1;
        }
    }
    const char *modes[] = {"read", "write", "both"};
    for (size_t n = 64u << 10; n <= big; n *= 4) {
        for (unsigned mode = HostSource; mode <= BothHosts; mode++) @autoreleasepool {
            char name[32];
            snprintf(name, sizeof(name), "%s%zuk", modes[mode - 1], n >> 10);
            if (measure(queue, (CopyCase){name, mode, 1, n, n})) {
                fprintf(stderr, "No-copy transfer failed: %s\n", name);
                return 1;
            }
        }
    }
    puts("No-copy transfers, pixels and guards: PASS");
    return 0;
}
