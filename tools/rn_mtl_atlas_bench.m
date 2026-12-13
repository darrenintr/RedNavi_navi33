// SPDX-License-Identifier: BSD-3-Clause
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { Side = 2048, Tile = 16, Warmup = 3, Frames = 21 };
typedef enum { ExternalByte, ExternalTiles, ExternalStripe, ExternalDense, Interleaved, NoExternal } ExternalWrite;

static int compare_ns(const void *a, const void *b) {
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static MTLRegion atlas_region(unsigned size, unsigned index, unsigned frame) {
    const unsigned across = Side / size;
    const unsigned slot = across == 1 ? 0 : 1 + (index * 127u + frame * 19u) % (across * across - 1);
    return MTLRegionMake2D(slot % across * size, slot / across * size, size, size);
}

// Update tiles or replace the whole plane, then consume it in a command
// buffer. Check both the Metal result and the externally visible plane.
static int run_atlas(id<MTLDevice> device, unsigned tiles, unsigned size, ExternalWrite pattern, unsigned reads) {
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
    const size_t stride = size + 4; // client padding is distinct from the IOSurface's
    uint32_t *tile = malloc(size * stride * sizeof(*tile));
    uint64_t update[Frames], complete[Frames], validation[Frames];
    int rc = 1;
    if (!tile || !atlas || !queue || !output.contents || IOSurfaceGetBytesPerRow(surface) != pitch ||
        IOSurfaceLock(surface, 0, NULL)) goto done;
    memset(reference, 0x51, expected.length);
    memcpy(IOSurfaceGetBaseAddress(surface), reference, expected.length);
    if (IOSurfaceUnlock(surface, 0, NULL)) goto done;
    for (unsigned f = 0; f < Warmup + Frames; f++) @autoreleasepool {
        for (unsigned y = 0; y < size; y++)
            for (unsigned x = 0; x < stride; x++)
                tile[y * stride + x] = 0xff000000u | f << 16 | (y & 255u) << 8 | (x & 255u);
        // A separate IOSurface client can change pixels between Metal updates.
        if (pattern != NoExternal && IOSurfaceLock(surface, 0, NULL)) goto done;
        uint8_t *pixels = pattern == NoExternal ? NULL : IOSurfaceGetBaseAddress(surface);
        if (pattern == ExternalByte || pattern == Interleaved) {
            reference[0] = pixels[0] = (uint8_t)(f + 1);
        } else if (pattern != NoExternal) {
            // Diagonal tiles span both corners. A narrow full-height band
            // rotates through the left, middle and right of the plane.
            const unsigned count = pattern == ExternalTiles ? 8 : 1;
            const unsigned width = pattern == ExternalDense ? Side : Tile;
            const unsigned height = pattern == ExternalTiles ? Tile : Side;
            for (unsigned i = 0; i < count; i++) {
                const size_t top = count == 1 ? 0 : i * (Side - height) / (count - 1);
                const size_t left = pattern == ExternalStripe ? f % 3 * (Side - width) / 2 : top;
                for (unsigned y = 0; y < height; y++) {
                    const size_t off = (top + y) * pitch + left * 4;
                    memset(reference + off, f + 1, width * 4);
                    memset(pixels + off, f + 1, width * 4);
                }
            }
        }
        if (pattern != NoExternal && IOSurfaceUnlock(surface, 0, NULL)) goto done;
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned i = 0; i < tiles; i++) {
            // Slot zero belongs to the external writer. Alternate seven more
            // edits with Metal writes, then exercise repeated CPU readers.
            if (pattern == Interleaved && i && !(i % 16)) {
                if (IOSurfaceLock(surface, 0, NULL)) goto done;
                const size_t off = i / 16 * pitch;
                reference[off] = ((uint8_t *)IOSurfaceGetBaseAddress(surface))[off] = (uint8_t)(f + i + 1);
                if (IOSurfaceUnlock(surface, 0, NULL)) goto done;
            }
            [atlas replaceRegion:atlas_region(size, i, f) mipmapLevel:0 withBytes:tile bytesPerRow:stride * sizeof(*tile)];
        }
        const uint64_t uploaded = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        for (unsigned y = 0; y < reads; y++) {
            uint32_t pixel = 0;
            [atlas getBytes:&pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(0, y, 1, 1) mipmapLevel:0];
            if (memcmp(&pixel, reference + y * pitch, 4)) goto done;
        }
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
            const MTLOrigin o = atlas_region(size, i, f).origin;
            for (unsigned j = 0; j < size; j++)
                memcpy(reference + (o.y + j) * pitch + o.x * 4, tile + j * stride, size * sizeof(*tile));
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
        if (f >= Warmup) {
            update[f - Warmup] = uploaded - start;
            complete[f - Warmup] = end - start;
            validation[f - Warmup] = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - end;
        }
    }
    qsort(update, Frames, sizeof(*update), compare_ns);
    qsort(complete, Frames, sizeof(*complete), compare_ns);
    qsort(validation, Frames, sizeof(*validation), compare_ns);
    static const char *const patterns[] = {"byte", "8 tiles", "stripe", "dense", "interleaved", "none"};
    printf("atlas %ux%u, %u %ux%u updates, %u frames, external %s, %u CPU reads: update p50/p95 %.3f/%.3f ms; "
           "through blit completion p50/p95 %.3f/%.3f ms; validation p50/p95 %.3f/%.3f ms; pixels and padding PASS\n",
           Side, Side, tiles, size, size, Frames, patterns[pattern], reads,
           update[Frames / 2] / 1e6, update[Frames * 95 / 100] / 1e6, complete[Frames / 2] / 1e6,
           complete[Frames * 95 / 100] / 1e6, validation[Frames / 2] / 1e6, validation[Frames * 95 / 100] / 1e6);
    rc = 0;
done:
    free(tile);
    CFRelease(surface);
    return rc;
}

int rn_mtl_atlas_bench(id<MTLDevice> device) {
    if (!device) return 1;
    return run_atlas(device, 1, Tile, ExternalByte, 0) || run_atlas(device, 128, Tile, ExternalByte, 0) ||
        run_atlas(device, 1, Tile, ExternalTiles, 0) || run_atlas(device, 1, Tile, ExternalStripe, 0) ||
        run_atlas(device, 1, Tile, ExternalDense, 0) || run_atlas(device, 1, Side, ExternalDense, 0) ||
        run_atlas(device, 128, Tile, NoExternal, 0) || run_atlas(device, 128, Tile, ExternalByte, 8) ||
        run_atlas(device, 128, Tile, Interleaved, 0) || run_atlas(device, 128, Tile, Interleaved, 8);
}
