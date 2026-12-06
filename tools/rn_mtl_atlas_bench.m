// SPDX-License-Identifier: BSD-3-Clause
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { Side = 2048, Tile = 16, TilePitch = Tile + 4, Warmup = 3, Frames = 21 };

static int compare_ns(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

// Update glyph-sized regions through Metal, then consume the whole atlas in a
// command buffer. Check both the Metal result and the externally visible plane.
static int run_atlas(id<MTLDevice> device, unsigned tiles) {
    const size_t row = Side * 4, pitch = row + 64;
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth: @(Side),
        (__bridge NSString *)kIOSurfaceHeight: @(Side),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch)
    };
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!surface) return 1;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:Side height:Side mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> atlas = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> output = [device newBufferWithLength:Side * row options:MTLResourceStorageModeShared];
    NSMutableData *expected = [NSMutableData dataWithLength:Side * pitch];
    uint8_t *reference = expected.mutableBytes;
    uint64_t update[Frames], complete[Frames];
    int rc = 1;
    if (!atlas || !queue || !output.contents || IOSurfaceGetBytesPerRow(surface) != pitch ||
        IOSurfaceLock(surface, 0, NULL)) goto done;
    memset(reference, 0x51, expected.length);
    memcpy(IOSurfaceGetBaseAddress(surface), reference, expected.length);
    if (IOSurfaceUnlock(surface, 0, NULL)) goto done;
    for (unsigned f = 0; f < Warmup + Frames; f++) @autoreleasepool {
        uint32_t tile[Tile][TilePitch];
        for (unsigned y = 0; y < Tile; y++)
            for (unsigned x = 0; x < TilePitch; x++) tile[y][x] = 0xff000000u | f << 16 | y << 8 | x;
        // A separate IOSurface client can change pixels between Metal updates.
        if (IOSurfaceLock(surface, 0, NULL)) goto done;
        reference[0] = ((uint8_t *)IOSurfaceGetBaseAddress(surface))[0] = (uint8_t)(f + 1);
        if (IOSurfaceUnlock(surface, 0, NULL)) goto done;
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < tiles; i++) {
            const unsigned slot = 1 + (i * 127u + f * 19u) % ((Side / Tile) * (Side / Tile) - 1);
            const MTLRegion region = MTLRegionMake2D(slot % (Side / Tile) * Tile, slot / (Side / Tile) * Tile, Tile, Tile);
            [atlas replaceRegion:region mipmapLevel:0 withBytes:tile bytesPerRow:sizeof(tile[0])];
        }
        const uint64_t uploaded = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        if (!blit) goto done;
        [blit copyFromTexture:atlas sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
            sourceSize:MTLSizeMake(Side, Side, 1) toBuffer:output destinationOffset:0
            destinationBytesPerRow:row destinationBytesPerImage:Side * row];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "atlas blit failed: %s\n", cb.error.description.UTF8String ?: "no completion");
            goto done;
        }
        for (unsigned i = 0; i < tiles; i++) {
            const unsigned slot = 1 + (i * 127u + f * 19u) % ((Side / Tile) * (Side / Tile) - 1);
            const size_t x = slot % (Side / Tile) * Tile, y = slot / (Side / Tile) * Tile;
            for (unsigned j = 0; j < Tile; j++) memcpy(reference + (y + j) * pitch + x * 4, tile[j], Tile * 4);
        }
        if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) goto done;
        BOOL ok = !memcmp(IOSurfaceGetBaseAddress(surface), reference, expected.length);
        if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL)) goto done;
        for (unsigned y = 0; ok && y < Side; y++)
            ok = !memcmp((const uint8_t *)output.contents + y * row, reference + y * pitch, row);
        if (!ok) {
            fprintf(stderr, "atlas pixels or padding differ on frame %u (%u tiles)\n", f, tiles);
            goto done;
        }
        if (f >= Warmup) { update[f - Warmup] = uploaded - start; complete[f - Warmup] = end - start; }
    }
    qsort(update, Frames, sizeof(*update), compare_ns);
    qsort(complete, Frames, sizeof(*complete), compare_ns);
    printf("atlas %ux%u, %u %ux%u updates, %u frames: update p50/p95 %.3f/%.3f ms; "
           "through blit completion p50/p95 %.3f/%.3f ms; pixels and padding PASS\n",
           Side, Side, tiles, Tile, Tile, Frames, update[Frames / 2] / 1e6, update[Frames * 95 / 100] / 1e6,
           complete[Frames / 2] / 1e6, complete[Frames * 95 / 100] / 1e6);
    rc = 0;
done:
    CFRelease(surface);
    return rc;
}

int rn_mtl_atlas_bench(id<MTLDevice> device) {
    if (!device) return 1;
    return run_atlas(device, 1) || run_atlas(device, 128);
}
