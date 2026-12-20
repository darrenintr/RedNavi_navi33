// SPDX-License-Identifier: BSD-3-Clause
// What a new private texture shows where nothing was written.
//
// Each round fills a texture array with a pattern and releases it, makes another texture of the same description,
// writes one level of one slice of it with a blit, and reads every level of every slice back. Everything the blit did
// not touch has to read as zeros; bytes of the first pattern there are the storage of the released texture showing
// through. Uses only ordinary Metal calls from this one process.
//
//   RN_METAL_COMPUTE=1 build/Release/rn_mtl_uninit_texture_check [--bundle system|<RedNaviMTLDriver.bundle>] [--rounds N]
//
// Exit status: 0 all zeros, 1 stale bytes were read, 2 the check could not run.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <mach-o/dyld.h>
#import <objc/message.h>
#import <objc/runtime.h>

static id<MTLDevice> deviceFromBundle(const char *path) {
    if (!path || !strcmp(path, "system")) return MTLCreateSystemDefaultDevice();
    NSBundle *bundle = [NSBundle bundleWithPath:@(path)];
    NSError *error = nil;
    if (![bundle loadAndReturnError:&error]) {
        fprintf(stderr, "cannot load %s: %s\n", path, error.localizedDescription.UTF8String ?: "unknown error");
        return nil;
    }
    Class deviceClass = objc_getClass("RedNaviMTLDevice");
    io_service_t service = IO_OBJECT_NULL;
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (deviceClass && IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane, kIORegistryIterateRecursively, &iterator) == KERN_SUCCESS) {
        io_object_t object;
        while (!service && (object = IOIteratorNext(iterator))) {
            if (IOObjectConformsTo(object, "IOAccelerator")) service = object;
            else IOObjectRelease(object);
        }
        IOObjectRelease(iterator);
    }
    if (!deviceClass || !service) { fprintf(stderr, "no RedNaviMTLDevice class or accelerator service\n"); return nil; }
    id allocated = ((id (*)(id, SEL))objc_msgSend)((id)deviceClass, sel_registerName("alloc"));
    return ((id (*)(id, SEL, unsigned))objc_msgSend)(allocated, sel_registerName("initWithAcceleratorPort:"), service);
}

typedef struct {
    const char *name;
    MTLPixelFormat format;
    NSUInteger block, blockBytes;                    // texels on a side of a block and bytes in a block (1 and the texel size when uncompressed)
    NSUInteger width, height, slices, levels;
} Case;

static NSUInteger levelSize(NSUInteger size, NSUInteger level) { size >>= level; return size ? size : 1; }
static NSUInteger rowBytes(const Case *c, NSUInteger level) { return (levelSize(c->width, level) + c->block - 1) / c->block * c->blockBytes; }
static NSUInteger levelBytes(const Case *c, NSUInteger level) { return rowBytes(c, level) * ((levelSize(c->height, level) + c->block - 1) / c->block); }

static BOOL finish(id<MTLCommandBuffer> commands, const char *what) {
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status == MTLCommandBufferStatusCompleted) return YES;
    fprintf(stderr, "%s: the command buffer ended with status %lu: %s\n", what, (unsigned long)commands.status,
            commands.error.localizedDescription.UTF8String ?: "no error");
    return NO;
}

static id<MTLTexture> makeTexture(id<MTLDevice> device, const Case *c) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = MTLTextureType2DArray;
    d.pixelFormat = c->format;
    d.width = c->width; d.height = c->height;
    d.arrayLength = c->slices;
    d.mipmapLevelCount = c->levels;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead;
    return [device newTextureWithDescriptor:d];
}

// Blits `pattern` into the given levels and slices of the texture.
static BOOL writeTexture(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> texture, const Case *c,
                         uint8_t pattern, NSUInteger sliceCount, NSUInteger levelCount) {
    id<MTLBuffer> source = [device newBufferWithLength:levelBytes(c, 0) options:MTLResourceStorageModeShared];
    if (!source) return NO;
    memset(source.contents, pattern, source.length);
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    for (NSUInteger slice = 0; slice < sliceCount; slice++) {
        for (NSUInteger level = 0; level < levelCount; level++) {
            [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:rowBytes(c, level) sourceBytesPerImage:levelBytes(c, level)
                      sourceSize:MTLSizeMake(levelSize(c->width, level), levelSize(c->height, level), 1)
                       toTexture:texture destinationSlice:slice destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }
    [blit endEncoding];
    return finish(commands, "write");
}

// Reads every level of every slice back and counts what is neither zero nor what was written.
static BOOL readTexture(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> texture, const Case *c,
                        uint8_t written, uint8_t stalePattern, uint64_t *staleBytes, uint64_t *otherBytes,
                        unsigned *staleSubresources, BOOL *writtenIntact) {
    NSUInteger total = 0;
    for (NSUInteger level = 0; level < c->levels; level++) total += levelBytes(c, level);
    id<MTLBuffer> out = [device newBufferWithLength:total * c->slices options:MTLResourceStorageModeShared];
    if (!out) return NO;
    memset(out.contents, 0x77, out.length);          // a value neither pattern uses: a copy that did not happen shows
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    NSUInteger offset = 0;
    for (NSUInteger slice = 0; slice < c->slices; slice++) {
        for (NSUInteger level = 0; level < c->levels; level++) {
            [blit copyFromTexture:texture sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(levelSize(c->width, level), levelSize(c->height, level), 1)
                         toBuffer:out destinationOffset:offset destinationBytesPerRow:rowBytes(c, level)
            destinationBytesPerImage:levelBytes(c, level)];
            offset += levelBytes(c, level);
        }
    }
    [blit endEncoding];
    if (!finish(commands, "read back")) return NO;
    const uint8_t *bytes = out.contents;
    offset = 0;
    *writtenIntact = YES;
    for (NSUInteger slice = 0; slice < c->slices; slice++) {
        for (NSUInteger level = 0; level < c->levels; level++) {
            const NSUInteger n = levelBytes(c, level);
            if (slice == 0 && level == 0) {
                for (NSUInteger i = 0; i < n; i++) if (bytes[offset + i] != written) { *writtenIntact = NO; break; }
            } else {
                uint64_t stale = 0, other = 0;
                for (NSUInteger i = 0; i < n; i++) {
                    const uint8_t b = bytes[offset + i];
                    if (b == stalePattern) stale++;
                    else if (b) other++;
                }
                if (stale || other) (*staleSubresources)++;
                *staleBytes += stale;
                *otherBytes += other;
            }
            offset += n;
        }
    }
    return YES;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "system";
        unsigned rounds = 4;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--bundle") && i + 1 < argc) bundlePath = argv[++i];
            else if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = (unsigned)strtoul(argv[++i], NULL, 10);
            else { fprintf(stderr, "usage: rn_mtl_uninit_texture_check [--bundle system|<bundle>] [--rounds N]\n"); return 2; }
        }
        id<MTLDevice> device = deviceFromBundle(bundlePath);
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!device || !queue) { fprintf(stderr, "no Metal device or command queue (is this process admitted? RN_METAL_COMPUTE=1)\n"); return 2; }
        printf("device: %s\n", device.name.UTF8String);
        // Which plug-in this process really runs: every loaded image of that name, so a second copy would show.
        for (uint32_t i = 0; i < _dyld_image_count(); i++) {
            const char *name = _dyld_get_image_name(i);
            if (name && strstr(name, "RedNaviMTLDriver")) printf("plug-in image: %s\n", name);
        }

        const Case cases[] = {
            {"RGBA8 256x256, 4 slices, 9 levels", MTLPixelFormatRGBA8Unorm, 1, 4, 256, 256, 4, 9},
            {"BC3 512x512, 6 slices, 10 levels", MTLPixelFormatBC3_RGBA, 4, 16, 512, 512, 6, 10},
            {"BC1 1024x1024, 2 slices, 11 levels", MTLPixelFormatBC1_RGBA, 4, 8, 1024, 1024, 2, 11},
            {"BC7 2048x2048, 1 slice, 12 levels", MTLPixelFormatBC7_RGBAUnorm, 4, 16, 2048, 2048, 1, 12},
        };
        int result = 0;
        for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
            const Case *c = &cases[k];
            uint64_t stale = 0, other = 0;
            unsigned subresources = 0, intactRounds = 0, ran = 0;
            for (unsigned round = 0; round < rounds; round++) {
                @autoreleasepool {
                    @autoreleasepool {
                        id<MTLTexture> first = makeTexture(device, c);
                        if (!first || !writeTexture(device, queue, first, c, 0xA5, c->slices, c->levels)) { result = 2; break; }
                    }
                    // The first texture is released here; an empty submission lets its storage be retired.
                    if (!finish([queue commandBuffer], "retire")) { result = 2; break; }
                    id<MTLTexture> second = makeTexture(device, c);
                    BOOL intact = NO;
                    if (!second || !writeTexture(device, queue, second, c, 0x3C, 1, 1) ||
                        !readTexture(device, queue, second, c, 0x3C, 0xA5, &stale, &other, &subresources, &intact)) { result = 2; break; }
                    intactRounds += intact ? 1 : 0;
                    ran++;
                }
            }
            if (result == 2) { printf("%-36s could not run\n", c->name); break; }
            const BOOL clean = !stale && !other && intactRounds == ran;
            printf("%-36s %s: %llu stale bytes, %llu other non-zero bytes in %u subresources over %u rounds; written level intact in %u/%u\n",
                   c->name, clean ? "ZERO" : "STALE", (unsigned long long)stale, (unsigned long long)other, subresources, ran, intactRounds, ran);
            if (!clean) result = 1;
        }
        return result;
    }
}
