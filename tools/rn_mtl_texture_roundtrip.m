// SPDX-License-Identifier: BSD-3-Clause
// Does what a program writes into a texture come back? Each case writes a known pattern into every level and
// slice through one of the upload paths a game uses, reads everything back with a blit, and compares.
//
//   RN_METAL_COMPUTE=1 build/Release/rn_mtl_texture_roundtrip [--bundle system|<RedNaviMTLDriver.bundle>]
//
// Uses only ordinary Metal calls from this one process. Exit status: 0 all match, 1 a case differs, 2 could not run.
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

typedef enum { ViaReplace, ViaBlit } Upload;
typedef enum { AllAtOnce, SmallestFirstWithUses } Order;   // the second is how a streamed texture arrives: low levels, drawn, then higher ones

typedef struct {
    const char *name;
    MTLTextureType type;
    MTLPixelFormat format;
    NSUInteger block, blockBytes;                    // texels on a side of a block, bytes in a block
    NSUInteger size, slices;                         // square; slices is 6 for a cube
    MTLStorageMode storage;
    Upload upload;
    Order order;
} Case;

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;

static NSUInteger levelSize(NSUInteger size, NSUInteger level) { size >>= level; return size ? size : 1; }
static NSUInteger levelCount(const Case *c) { NSUInteger n = 1; for (NSUInteger s = c->size; s > 1; s >>= 1) n++; return n; }
static NSUInteger rowBytes(const Case *c, NSUInteger level) { return (levelSize(c->size, level) + c->block - 1) / c->block * c->blockBytes; }
static NSUInteger levelBytes(const Case *c, NSUInteger level) { return rowBytes(c, level) * ((levelSize(c->size, level) + c->block - 1) / c->block); }
static uint8_t expected(NSUInteger slice, NSUInteger level, NSUInteger i) { return (uint8_t)(1 + (slice * 31 + level * 17 + i * 7 + i / 251) % 251); }

static BOOL finish(id<MTLCommandBuffer> commands, const char *what) {
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status == MTLCommandBufferStatusCompleted) return YES;
    fprintf(stderr, "%s: status %lu: %s\n", what, (unsigned long)commands.status, commands.error.localizedDescription.UTF8String ?: "no error");
    return NO;
}

static id<MTLTexture> makeTexture(const Case *c, NSUInteger levels) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = c->type;
    d.pixelFormat = c->format;
    d.width = d.height = c->size;
    if (c->type == MTLTextureType2DArray) d.arrayLength = c->slices;
    d.mipmapLevelCount = levels;
    d.storageMode = c->storage;
    d.usage = MTLTextureUsageShaderRead;
    return [gDevice newTextureWithDescriptor:d];
}

static BOOL writeLevel(id<MTLTexture> texture, const Case *c, NSUInteger slice, NSUInteger level, id<MTLBlitCommandEncoder> blit) {
    const NSUInteger n = levelBytes(c, level), side = levelSize(c->size, level);
    if (c->upload == ViaReplace) {
        uint8_t *bytes = malloc(n);
        for (NSUInteger i = 0; i < n; i++) bytes[i] = expected(slice, level, i);
        [texture replaceRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:level slice:slice withBytes:bytes
                   bytesPerRow:rowBytes(c, level) bytesPerImage:0];
        free(bytes);
        return YES;
    }
    id<MTLBuffer> source = [gDevice newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (!source) return NO;
    uint8_t *bytes = source.contents;
    for (NSUInteger i = 0; i < n; i++) bytes[i] = expected(slice, level, i);
    [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:rowBytes(c, level) sourceBytesPerImage:n
              sourceSize:MTLSizeMake(side, side, 1) toTexture:texture destinationSlice:slice destinationLevel:level
       destinationOrigin:MTLOriginMake(0, 0, 0)];
    return YES;
}

// A use of the texture by the card between two uploads: one level is copied out and thrown away.
static BOOL touch(id<MTLTexture> texture, const Case *c, NSUInteger level) {
    id<MTLBuffer> out = [gDevice newBufferWithLength:levelBytes(c, level) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> commands = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    const NSUInteger side = levelSize(c->size, level);
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                 toBuffer:out destinationOffset:0 destinationBytesPerRow:rowBytes(c, level) destinationBytesPerImage:levelBytes(c, level)];
    [blit endEncoding];
    return finish(commands, "touch");
}

// Reads one level of one slice; `wantZero` compares against zeros instead of the pattern. Returns the number of wrong bytes, or -1.
static long long checkLevel(id<MTLTexture> texture, const Case *c, NSUInteger slice, NSUInteger level, BOOL wantZero, NSUInteger *firstWrong) {
    const NSUInteger n = levelBytes(c, level), side = levelSize(c->size, level);
    id<MTLBuffer> out = [gDevice newBufferWithLength:n options:MTLResourceStorageModeShared];
    if (!out) return -1;
    memset(out.contents, 0, n);
    id<MTLCommandBuffer> commands = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                 toBuffer:out destinationOffset:0 destinationBytesPerRow:rowBytes(c, level) destinationBytesPerImage:n];
    [blit endEncoding];
    if (!finish(commands, "read back")) return -1;
    const uint8_t *bytes = out.contents;
    long long wrong = 0;
    for (NSUInteger i = 0; i < n; i++) {
        if (bytes[i] != (wantZero ? 0 : expected(slice, level, i))) { if (!wrong && firstWrong) *firstWrong = i; wrong++; }
    }
    return wrong;
}

static int report(const char *name, long long wrong, unsigned wrongSubresources, unsigned subresources, const char *detail) {
    if (wrong < 0) { printf("%-64s could not run\n", name); return 2; }
    printf("%-64s %s", name, wrong ? "DIFFERENT" : "match");
    if (wrong) printf(": %lld wrong bytes in %u of %u subresources%s%s", wrong, wrongSubresources, subresources, detail[0] ? "; " : "", detail);
    printf("\n");
    return wrong ? 1 : 0;
}

static int runUpload(const Case *c) {
    @autoreleasepool {
        const NSUInteger levels = levelCount(c);
        id<MTLTexture> texture = makeTexture(c, levels);
        if (!texture) return report(c->name, -1, 0, 0, "");
        if (c->order == AllAtOnce) {
            id<MTLCommandBuffer> commands = c->upload == ViaBlit ? [gQueue commandBuffer] : nil;
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            for (NSUInteger slice = 0; slice < c->slices; slice++)
                for (NSUInteger level = 0; level < levels; level++)
                    if (!writeLevel(texture, c, slice, level, blit)) return report(c->name, -1, 0, 0, "");
            [blit endEncoding];
            if (commands && !finish(commands, "upload")) return report(c->name, -1, 0, 0, "");
        } else {
            for (NSUInteger step = 0; step < levels; step++) {
                const NSUInteger level = levels - 1 - step;
                id<MTLCommandBuffer> commands = c->upload == ViaBlit ? [gQueue commandBuffer] : nil;
                id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
                for (NSUInteger slice = 0; slice < c->slices; slice++)
                    if (!writeLevel(texture, c, slice, level, blit)) return report(c->name, -1, 0, 0, "");
                [blit endEncoding];
                if (commands && !finish(commands, "upload")) return report(c->name, -1, 0, 0, "");
                if (!touch(texture, c, levels - 1)) return report(c->name, -1, 0, 0, "");
            }
        }
        long long wrong = 0;
        unsigned wrongSubresources = 0, subresources = 0;
        char detail[160] = "";
        for (NSUInteger slice = 0; slice < c->slices; slice++) {
            for (NSUInteger level = 0; level < levels; level++) {
                NSUInteger first = 0;
                const long long w = checkLevel(texture, c, slice, level, NO, &first);
                if (w < 0) return report(c->name, -1, 0, 0, "");
                subresources++;
                if (w) {
                    if (!wrong) snprintf(detail, sizeof(detail), "first at slice %lu level %lu byte %lu of %lu", (unsigned long)slice,
                                         (unsigned long)level, (unsigned long)first, (unsigned long)levelBytes(c, level));
                    wrong += w;
                    wrongSubresources++;
                }
            }
        }
        return report(c->name, wrong, wrongSubresources, subresources, detail);
    }
}

// generateMipmaps: a level 0 of one colour has to give that colour at every level.
static int runMipmaps(const char *name, MTLTextureType type, MTLStorageMode storage, Upload upload) {
    @autoreleasepool {
        Case c = {name, type, MTLPixelFormatRGBA8Unorm, 1, 4, 128, type == MTLTextureTypeCube ? 6 : 1, storage, upload, AllAtOnce};
        const NSUInteger levels = levelCount(&c), n = levelBytes(&c, 0);
        id<MTLTexture> texture = makeTexture(&c, levels);
        if (!texture) return report(name, -1, 0, 0, "");
        static const uint8_t colour[4] = {0x40, 0x80, 0xC0, 0xFF};
        id<MTLBuffer> source = [gDevice newBufferWithLength:n options:MTLResourceStorageModeShared];
        uint8_t *bytes = source.contents;
        for (NSUInteger i = 0; i < n; i++) bytes[i] = colour[i & 3];
        id<MTLCommandBuffer> commands = [gQueue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        for (NSUInteger slice = 0; slice < c.slices; slice++) {
            if (upload == ViaReplace)
                [texture replaceRegion:MTLRegionMake2D(0, 0, c.size, c.size) mipmapLevel:0 slice:slice withBytes:bytes bytesPerRow:c.size * 4 bytesPerImage:0];
            else
                [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:c.size * 4 sourceBytesPerImage:n sourceSize:MTLSizeMake(c.size, c.size, 1)
                           toTexture:texture destinationSlice:slice destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        [blit generateMipmapsForTexture:texture];
        [blit endEncoding];
        if (!finish(commands, "mipmaps")) return report(name, -1, 0, 0, "");
        long long wrong = 0;
        unsigned wrongSubresources = 0, subresources = 0;
        char detail[160] = "";
        for (NSUInteger slice = 0; slice < c.slices; slice++) {
            for (NSUInteger level = 0; level < levels; level++) {
                const NSUInteger m = levelBytes(&c, level), side = levelSize(c.size, level);
                id<MTLBuffer> out = [gDevice newBufferWithLength:m options:MTLResourceStorageModeShared];
                memset(out.contents, 0, m);
                id<MTLCommandBuffer> read = [gQueue commandBuffer];
                id<MTLBlitCommandEncoder> rb = [read blitCommandEncoder];
                [rb copyFromTexture:texture sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                           toBuffer:out destinationOffset:0 destinationBytesPerRow:side * 4 destinationBytesPerImage:m];
                [rb endEncoding];
                if (!finish(read, "read back")) return report(name, -1, 0, 0, "");
                const uint8_t *got = out.contents;
                long long w = 0;
                for (NSUInteger i = 0; i < m; i++) if (got[i] != colour[i & 3]) w++;
                subresources++;
                if (w) {
                    if (!wrong) snprintf(detail, sizeof(detail), "first at slice %lu level %lu: %02x %02x %02x %02x", (unsigned long)slice,
                                         (unsigned long)level, got[0], got[1], got[2], got[3]);
                    wrong += w;
                    wrongSubresources++;
                }
            }
        }
        return report(name, wrong, wrongSubresources, subresources, detail);
    }
}

// A texture-to-texture copy into one slice of a new array: that slice gets the pattern, the others stay zero.
static int runCopy(const char *name, MTLPixelFormat format, NSUInteger block, NSUInteger blockBytes) {
    @autoreleasepool {
        Case one = {name, MTLTextureType2D, format, block, blockBytes, 256, 1, MTLStorageModePrivate, ViaBlit, AllAtOnce};
        Case array = one;
        array.type = MTLTextureType2DArray;
        array.slices = 4;
        id<MTLTexture> source = makeTexture(&one, 1), target = makeTexture(&array, 1);
        if (!source || !target) return report(name, -1, 0, 0, "");
        id<MTLCommandBuffer> commands = [gQueue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        if (!writeLevel(source, &one, 0, 0, blit)) return report(name, -1, 0, 0, "");
        [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1)
                    toTexture:target destinationSlice:2 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        if (!finish(commands, "copy")) return report(name, -1, 0, 0, "");
        long long wrong = 0;
        unsigned wrongSubresources = 0;
        char detail[160] = "";
        for (NSUInteger slice = 0; slice < 4; slice++) {
            // The pattern was made for slice 0 of the source, so the copied slice is compared as slice 0.
            NSUInteger first = 0;
            long long w;
            if (slice == 2) {
                id<MTLBuffer> out = [gDevice newBufferWithLength:levelBytes(&one, 0) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> read = [gQueue commandBuffer];
                id<MTLBlitCommandEncoder> rb = [read blitCommandEncoder];
                [rb copyFromTexture:target sourceSlice:2 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1)
                           toBuffer:out destinationOffset:0 destinationBytesPerRow:rowBytes(&one, 0) destinationBytesPerImage:levelBytes(&one, 0)];
                [rb endEncoding];
                if (!finish(read, "read back")) return report(name, -1, 0, 0, "");
                const uint8_t *got = out.contents;
                w = 0;
                for (NSUInteger i = 0; i < levelBytes(&one, 0); i++) if (got[i] != expected(0, 0, i)) { if (!w) first = i; w++; }
            } else {
                w = checkLevel(target, &array, slice, 0, YES, &first);
            }
            if (w < 0) return report(name, -1, 0, 0, "");
            if (w) {
                if (!wrong) snprintf(detail, sizeof(detail), "first at slice %lu byte %lu", (unsigned long)slice, (unsigned long)first);
                wrong += w;
                wrongSubresources++;
            }
        }
        return report(name, wrong, wrongSubresources, 4, detail);
    }
}

// What a streaming game does when a texture grows: the levels of the old texture move one level down a texture twice
// its size, each copy sized in whole blocks (so the size of a small level reaches past its last texel).
static int runMipTail(const char *name, MTLPixelFormat format, NSUInteger block, NSUInteger blockBytes, NSUInteger size) {
    @autoreleasepool {
        Case small = {name, MTLTextureType2D, format, block, blockBytes, size, 1, MTLStorageModePrivate, ViaBlit, AllAtOnce};
        Case big = small;
        big.size = size * 2;
        const NSUInteger levels = levelCount(&small);
        id<MTLTexture> source = makeTexture(&small, levels), target = makeTexture(&big, levels + 1);
        if (!source || !target) return report(name, -1, 0, 0, "");
        id<MTLCommandBuffer> upload = [gQueue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [upload blitCommandEncoder];
        for (NSUInteger level = 0; level < levels; level++)
            if (!writeLevel(source, &small, 0, level, blit)) return report(name, -1, 0, 0, "");
        [blit endEncoding];
        if (!finish(upload, "upload")) return report(name, -1, 0, 0, "");
        id<MTLCommandBuffer> move = [gQueue commandBuffer];
        blit = [move blitCommandEncoder];
        for (NSUInteger level = 0; level < levels; level++) {
            const NSUInteger rounded = (levelSize(size, level) + block - 1) / block * block;
            [blit copyFromTexture:source sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(rounded, rounded, 1)
                        toTexture:target destinationSlice:0 destinationLevel:level + 1 destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
        [blit endEncoding];
        [move commit];
        [move waitUntilCompleted];
        if (move.status != MTLCommandBufferStatusCompleted) {
            printf("%-64s REFUSED: %s\n", name, move.error.localizedDescription.UTF8String ?: "the command buffer failed");
            return 1;
        }
        long long wrong = 0;
        unsigned wrongSubresources = 0;
        char detail[160] = "";
        for (NSUInteger level = 0; level < levels; level++) {
            const NSUInteger n = levelBytes(&small, level), side = levelSize(size, level);
            id<MTLBuffer> out = [gDevice newBufferWithLength:n options:MTLResourceStorageModeShared];
            memset(out.contents, 0, n);
            id<MTLCommandBuffer> read = [gQueue commandBuffer];
            id<MTLBlitCommandEncoder> rb = [read blitCommandEncoder];
            [rb copyFromTexture:target sourceSlice:0 sourceLevel:level + 1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                       toBuffer:out destinationOffset:0 destinationBytesPerRow:rowBytes(&small, level) destinationBytesPerImage:n];
            [rb endEncoding];
            if (!finish(read, "read back")) return report(name, -1, 0, 0, "");
            const uint8_t *got = out.contents;
            long long w = 0;
            NSUInteger first = 0;
            for (NSUInteger i = 0; i < n; i++) if (got[i] != expected(0, level, i)) { if (!w) first = i; w++; }
            if (w) {
                if (!wrong) snprintf(detail, sizeof(detail), "first at destination level %lu byte %lu of %lu", (unsigned long)(level + 1),
                                     (unsigned long)first, (unsigned long)n);
                wrong += w;
                wrongSubresources++;
            }
        }
        return report(name, wrong, wrongSubresources, (unsigned)levels, detail);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "system";
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--bundle") && i + 1 < argc) bundlePath = argv[++i];
            else { fprintf(stderr, "usage: rn_mtl_texture_roundtrip [--bundle system|<bundle>]\n"); return 2; }
        }
        gDevice = deviceFromBundle(bundlePath);
        gQueue = [gDevice newCommandQueue];
        if (!gDevice || !gQueue) { fprintf(stderr, "no Metal device or command queue (is this process admitted? RN_METAL_COMPUTE=1)\n"); return 2; }
        printf("device: %s\n", gDevice.name.UTF8String);
        for (uint32_t i = 0; i < _dyld_image_count(); i++) {
            const char *name = _dyld_get_image_name(i);
            if (name && strstr(name, "/MacOS/RedNaviMTLDriver")) printf("plug-in image: %s\n", name);
        }
        const MTLPixelFormat rgba = MTLPixelFormatRGBA8Unorm, bc3 = MTLPixelFormatBC3_RGBA, bc1 = MTLPixelFormatBC1_RGBA;
        const Case cases[] = {
            {"replaceRegion, shared RGBA8 2D", MTLTextureType2D, rgba, 1, 4, 256, 1, MTLStorageModeShared, ViaReplace, AllAtOnce},
            {"replaceRegion, managed RGBA8 2D", MTLTextureType2D, rgba, 1, 4, 256, 1, MTLStorageModeManaged, ViaReplace, AllAtOnce},
            {"replaceRegion, shared BC3 2D", MTLTextureType2D, bc3, 4, 16, 512, 1, MTLStorageModeShared, ViaReplace, AllAtOnce},
            {"replaceRegion, managed BC3 2D", MTLTextureType2D, bc3, 4, 16, 512, 1, MTLStorageModeManaged, ViaReplace, AllAtOnce},
            {"replaceRegion, managed BC1 2D", MTLTextureType2D, bc1, 4, 8, 1024, 1, MTLStorageModeManaged, ViaReplace, AllAtOnce},
            {"replaceRegion, managed RGBA8 2D array", MTLTextureType2DArray, rgba, 1, 4, 128, 4, MTLStorageModeManaged, ViaReplace, AllAtOnce},
            {"replaceRegion, managed RGBA8 cube", MTLTextureTypeCube, rgba, 1, 4, 128, 6, MTLStorageModeManaged, ViaReplace, AllAtOnce},
            {"replaceRegion, managed BC3 cube", MTLTextureTypeCube, bc3, 4, 16, 128, 6, MTLStorageModeManaged, ViaReplace, AllAtOnce},
            {"replaceRegion, managed RGBA8 2D, smallest level first with uses", MTLTextureType2D, rgba, 1, 4, 256, 1, MTLStorageModeManaged, ViaReplace, SmallestFirstWithUses},
            {"replaceRegion, managed BC3 2D, smallest level first with uses", MTLTextureType2D, bc3, 4, 16, 512, 1, MTLStorageModeManaged, ViaReplace, SmallestFirstWithUses},
            {"replaceRegion, shared BC3 2D, smallest level first with uses", MTLTextureType2D, bc3, 4, 16, 512, 1, MTLStorageModeShared, ViaReplace, SmallestFirstWithUses},
            {"blit, private RGBA8 2D", MTLTextureType2D, rgba, 1, 4, 256, 1, MTLStorageModePrivate, ViaBlit, AllAtOnce},
            {"blit, private BC3 2D array", MTLTextureType2DArray, bc3, 4, 16, 512, 4, MTLStorageModePrivate, ViaBlit, AllAtOnce},
            {"blit, private RGBA8 cube", MTLTextureTypeCube, rgba, 1, 4, 128, 6, MTLStorageModePrivate, ViaBlit, AllAtOnce},
            {"blit, private BC3 cube", MTLTextureTypeCube, bc3, 4, 16, 128, 6, MTLStorageModePrivate, ViaBlit, AllAtOnce},
            {"blit, private RGBA8 2D, smallest level first with uses", MTLTextureType2D, rgba, 1, 4, 256, 1, MTLStorageModePrivate, ViaBlit, SmallestFirstWithUses},
            {"blit, private BC3 2D, smallest level first with uses", MTLTextureType2D, bc3, 4, 16, 512, 1, MTLStorageModePrivate, ViaBlit, SmallestFirstWithUses},
            {"blit, managed BC3 2D, smallest level first with uses", MTLTextureType2D, bc3, 4, 16, 512, 1, MTLStorageModeManaged, ViaBlit, SmallestFirstWithUses},
        };
        int result = 0;
        for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
            const int r = runUpload(&cases[k]);
            if (r > result) result = r;
        }
        const int extra[] = {
            runMipmaps("generateMipmaps, private RGBA8 2D", MTLTextureType2D, MTLStorageModePrivate, ViaBlit),
            runMipmaps("generateMipmaps, managed RGBA8 2D after replaceRegion", MTLTextureType2D, MTLStorageModeManaged, ViaReplace),
            runMipmaps("generateMipmaps, private RGBA8 cube", MTLTextureTypeCube, MTLStorageModePrivate, ViaBlit),
            runMipmaps("generateMipmaps, managed RGBA8 cube after replaceRegion", MTLTextureTypeCube, MTLStorageModeManaged, ViaReplace),
            runCopy("texture copy into slice 2 of a new RGBA8 array", rgba, 1, 4),
            runCopy("texture copy into slice 2 of a new BC3 array", bc3, 4, 16),
            runMipTail("levels moved into a texture twice the size, BC3 32x32", bc3, 4, 16, 32),
            runMipTail("levels moved into a texture twice the size, BC1 512x512", bc1, 4, 8, 512),
            runMipTail("levels moved into a texture twice the size, BC3 52x52", bc3, 4, 16, 52),
            runMipTail("levels moved into a texture twice the size, BC3 576x576", bc3, 4, 16, 576),
            runMipTail("levels moved into a texture twice the size, RGBA8 64x64", rgba, 1, 4, 64),
        };
        for (size_t k = 0; k < sizeof(extra) / sizeof(extra[0]); k++) if (extra[k] > result) result = extra[k];
        return result;
    }
}
