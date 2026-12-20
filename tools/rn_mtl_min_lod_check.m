// SPDX-License-Identifier: BSD-3-Clause
// Does a minimum level of detail keep a draw away from the top levels of a texture? A streamed texture has only its
// small levels at first and is drawn with the minimum set to the first level that is there; a driver that ignores
// the minimum samples a level that was never written.
//
// The texture here has red top levels (0-2) and green small levels (3-6), or no top levels at all. Each case draws
// it one texel to one pixel (the natural level is 0) with a minimum of 3 and reads the target back: green is right.
//
//   RN_METAL_COMPUTE=1 build/Release/rn_mtl_min_lod_check [--bundle system|<RedNaviMTLDriver.bundle>]
//
// Uses only ordinary Metal calls from this one process. Exit status: 0 all as expected, 1 a case differs, 2 could not run.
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

static NSString *const kSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 position [[position]]; float2 uv; };\n"
    "vertex V vmain(uint vid [[vertex_id]]) {\n"
    "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
    "    V o; o.position = float4(p * 2.0 - 1.0, 0.0, 1.0); o.uv = p; return o;\n"
    "}\n"
    "fragment float4 fplain(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "    return t.sample(s, in.uv);\n"
    "}\n"
    "fragment float4 fclamp(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "    return t.sample(s, in.uv, min_lod_clamp(3.0));\n"
    "}\n";

enum { kSize = 64, kLevels = 7, kFirstSmall = 3 };

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;

static BOOL finish(id<MTLCommandBuffer> commands, const char *what) {
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status == MTLCommandBufferStatusCompleted) return YES;
    fprintf(stderr, "%s: status %lu: %s\n", what, (unsigned long)commands.status, commands.error.localizedDescription.UTF8String ?: "no error");
    return NO;
}

// Levels from `first` on get one colour each: red for the top levels, green for the small ones.
static id<MTLTexture> makeTexture(NSUInteger first) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:kSize height:kSize mipmapped:YES];
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [gDevice newTextureWithDescriptor:d];
    if (!texture || texture.mipmapLevelCount != kLevels) return nil;
    id<MTLCommandBuffer> commands = [gQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    for (NSUInteger level = first; level < kLevels; level++) {
        const NSUInteger side = kSize >> level, n = side * side * 4;
        id<MTLBuffer> source = [gDevice newBufferWithLength:n options:MTLResourceStorageModeShared];
        uint8_t *bytes = source.contents;
        for (NSUInteger i = 0; i < n; i += 4) {
            bytes[i] = level < kFirstSmall ? 255 : 0;
            bytes[i + 1] = level < kFirstSmall ? 0 : 255;
            bytes[i + 2] = 0;
            bytes[i + 3] = 255;
        }
        [blit copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:side * 4 sourceBytesPerImage:n sourceSize:MTLSizeMake(side, side, 1)
                   toTexture:texture destinationSlice:0 destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0)];
    }
    [blit endEncoding];
    return finish(commands, "upload") ? texture : nil;
}

static id<MTLSamplerState> makeSampler(MTLSamplerMipFilter mip, float lodMin) {
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.minFilter = d.magFilter = MTLSamplerMinMagFilterNearest;
    d.mipFilter = mip;
    d.sAddressMode = d.tAddressMode = MTLSamplerAddressModeRepeat;
    d.lodMinClamp = lodMin;
    return [gDevice newSamplerStateWithDescriptor:d];
}

static const char *colourName(const uint8_t *p) {
    static char other[40];
    if (p[0] > 200 && p[1] < 50 && p[2] < 50) return "red (a top level)";
    if (p[0] < 50 && p[1] > 200 && p[2] < 50) return "green (a small level)";
    if (p[0] < 50 && p[1] < 50 && p[2] > 200) return "blue (nothing was drawn)";
    if (p[0] < 8 && p[1] < 8 && p[2] < 8) return p[3] < 8 ? "transparent black (an unwritten level)" : "black";
    snprintf(other, sizeof(other), "%02x %02x %02x %02x", p[0], p[1], p[2], p[3]);
    return other;
}

// Draws the texture over a 64x64 target and returns the centre pixel. encoderClamp > 0 sets the minimum on the encoder instead.
static BOOL draw(id<MTLRenderPipelineState> pipeline, id<MTLTexture> texture, id<MTLSamplerState> sampler, float encoderClamp, uint8_t pixel[4]) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:kSize height:kSize mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [gDevice newTextureWithDescriptor:td];
    id<MTLBuffer> out = [gDevice newBufferWithLength:kSize * kSize * 4 options:MTLResourceStorageModeShared];
    if (!target || !out) return NO;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> commands = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
    [render setRenderPipelineState:pipeline];
    [render setFragmentTexture:texture atIndex:0];
    if (encoderClamp > 0) [render setFragmentSamplerState:sampler lodMinClamp:encoderClamp lodMaxClamp:1000.0f atIndex:0];
    else [render setFragmentSamplerState:sampler atIndex:0];
    [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [render endEncoding];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kSize, kSize, 1)
                 toBuffer:out destinationOffset:0 destinationBytesPerRow:kSize * 4 destinationBytesPerImage:kSize * kSize * 4];
    [blit endEncoding];
    if (!finish(commands, "draw")) return NO;
    memcpy(pixel, (const uint8_t *)out.contents + ((kSize / 2) * kSize + kSize / 2) * 4, 4);
    return YES;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *bundlePath = "system";
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--bundle") && i + 1 < argc) bundlePath = argv[++i];
            else { fprintf(stderr, "usage: rn_mtl_min_lod_check [--bundle system|<bundle>]\n"); return 2; }
        }
        gDevice = deviceFromBundle(bundlePath);
        gQueue = [gDevice newCommandQueue];
        if (!gDevice || !gQueue) { fprintf(stderr, "no Metal device or command queue (is this process admitted? RN_METAL_COMPUTE=1)\n"); return 2; }
        printf("device: %s\n", gDevice.name.UTF8String);
        for (uint32_t i = 0; i < _dyld_image_count(); i++) {
            const char *name = _dyld_get_image_name(i);
            if (name && strstr(name, "/MacOS/RedNaviMTLDriver")) printf("plug-in image: %s\n", name);
        }
        NSError *error = nil;
        id<MTLLibrary> library = [gDevice newLibraryWithSource:kSource options:nil error:&error];
        if (!library) { fprintf(stderr, "the shaders did not compile: %s\n", error.localizedDescription.UTF8String ?: "?"); return 2; }
        id<MTLRenderPipelineState> pipelines[2];
        NSString *const fragments[2] = {@"fplain", @"fclamp"};
        for (int k = 0; k < 2; k++) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [library newFunctionWithName:@"vmain"];
            pd.fragmentFunction = [library newFunctionWithName:fragments[k]];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pipelines[k] = [gDevice newRenderPipelineStateWithDescriptor:pd error:&error];
            if (!pipelines[k]) { fprintf(stderr, "no pipeline for %s: %s\n", fragments[k].UTF8String, error.localizedDescription.UTF8String ?: "?"); return 2; }
        }
        id<MTLTexture> full = makeTexture(0), smallOnly = makeTexture(kFirstSmall);
        if (!full || !smallOnly) { fprintf(stderr, "the textures could not be made\n"); return 2; }
        id<MTLSamplerState> plainLinear = makeSampler(MTLSamplerMipFilterLinear, 0), plainNearest = makeSampler(MTLSamplerMipFilterNearest, 0),
            clampLinear = makeSampler(MTLSamplerMipFilterLinear, kFirstSmall), clampNearest = makeSampler(MTLSamplerMipFilterNearest, kFirstSmall);

        struct { const char *name; int pipeline; id<MTLTexture> texture; id<MTLSamplerState> sampler; float encoderClamp; const char *want; } cases[] = {
            {"control: no minimum, all levels present", 0, full, plainLinear, 0, "red"},
            {"sampler lodMinClamp 3, mip linear, all levels present", 0, full, clampLinear, 0, "green"},
            {"sampler lodMinClamp 3, mip nearest, all levels present", 0, full, clampNearest, 0, "green"},
            {"sampler lodMinClamp 3, mip linear, top levels never written", 0, smallOnly, clampLinear, 0, "green"},
            {"encoder lodMinClamp 3, all levels present", 0, full, plainLinear, kFirstSmall, "green"},
            {"encoder lodMinClamp 3, top levels never written", 0, smallOnly, plainNearest, kFirstSmall, "green"},
            {"shader min_lod_clamp(3), all levels present", 1, full, plainLinear, 0, "green"},
            {"shader min_lod_clamp(3), top levels never written", 1, smallOnly, plainLinear, 0, "green"},
        };
        int result = 0;
        for (size_t k = 0; k < sizeof(cases) / sizeof(cases[0]); k++) {
            uint8_t pixel[4] = {0};
            if (!draw(pipelines[cases[k].pipeline], cases[k].texture, cases[k].sampler, cases[k].encoderClamp, pixel)) {
                printf("%-58s could not run\n", cases[k].name);
                return 2;
            }
            const char *got = colourName(pixel);
            const BOOL ok = !strncmp(got, cases[k].want, strlen(cases[k].want));
            printf("%-58s %s: %s\n", cases[k].name, ok ? "as expected" : "WRONG", got);
            if (!ok) result = 1;
        }
        return result;
    }
}
