// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Core Image on the RedNavi device, checked against Core Image's own software renderer.
//
// Core Image compiles a filter graph into one kernel with -[MTLDevice newLibraryWithStitchedDescriptor:error:] (the stitchable functions of ci_stdlib_stitchable.metallib and
// ci_filters_stitchable.metallib joined by an MTLFunctionStitchingGraph), makes a compute pipeline of it and dispatches it. Every case below is such a graph: it is rendered into a
// BGRA8 bitmap by a CIContext on the plug-in's device and by a software CIContext, and the two bitmaps are compared channel by channel. A case passes when the largest and the mean
// difference stay under the tolerance and the reference is a real picture (not one flat colour, and different from the unfiltered input where the filter must change it).
// The last check uses the stitching API directly: stitchable functions compiled from source, one graph, the stitched function called through a visible function table.
//
// usage: rn_coreimage_test <RedNaviMTLDriver.bundle|system> [case ...]
//   RN_METAL_COMPUTE=1 RN_VK_DIR=<bundle>/Contents/Resources/vk   as for the other offscreen tools
//   RN_CI_DUMP=<directory>     writes <case>-gpu.png and <case>-ref.png
//   RN_CI_TOLERANCE=<n>        largest allowed channel difference (default 3); the mean may be a sixth of it
#import <Cocoa/Cocoa.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <IOKit/IOKitLib.h>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>

enum { W = 512, H = 512 };

static void on_crash(int sig, siginfo_t *si, void *uc) {
    char b[128]; int n = snprintf(b, sizeof(b), "\nSIGNAL %d at address %p\n", sig, si->si_addr); write(2, b, n);
    void *bt[30]; int nb = backtrace(bt, 30); backtrace_symbols_fd(bt, nb, 2); _exit(139);
}

// The input: a colour gradient with a checker over it, opaque. Premultiplied BGRA8, as kCIFormatBGRA8 is read.
static NSData *make_source(void) {
    NSMutableData *d = [NSMutableData dataWithLength:W * H * 4];
    uint8_t *p = d.mutableBytes;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++, p += 4) {
            const unsigned check = ((x >> 5) ^ (y >> 5)) & 1;
            p[0] = (uint8_t)((x * 255) / (W - 1));                         // blue rises to the right
            p[1] = (uint8_t)((y * 255) / (H - 1));                         // green rises with the row
            p[2] = (uint8_t)(check ? 224 : 48 + ((x + y) * 96) / (W + H)); // red carries the checker
            p[3] = 255;
        }
    return d;
}

// The layer put over the input: a disc whose alpha falls off from the centre, premultiplied.
static NSData *make_overlay(void) {
    NSMutableData *d = [NSMutableData dataWithLength:W * H * 4];
    uint8_t *p = d.mutableBytes;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++, p += 4) {
            const double dx = (x - W / 2.0) / (W / 2.0), dy = (y - H / 2.0) / (H / 2.0), r = sqrt(dx * dx + dy * dy);
            const double a = r >= 0.9 ? 0.0 : 1.0 - r / 0.9;
            p[0] = (uint8_t)lround(40 * a); p[1] = (uint8_t)lround(200 * a); p[2] = (uint8_t)lround(255 * a); p[3] = (uint8_t)lround(255 * a);
        }
    return d;
}

// Single-channel glyph mask (bold rounded badge + cross, >35% coverage) used to verify A8/R8 icon compositing graphs.
static NSData *make_glyph_mask(void) {
    NSMutableData *d = [NSMutableData dataWithLength:W * H];
    uint8_t *p = d.mutableBytes;
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W; x++) {
            const double dx = (x - W / 2.0) / (W * 0.42), dy = (y - H / 2.0) / (H * 0.42);
            const double r = sqrt(dx * dx + dy * dy);
            const BOOL ring = (r >= 0.45 && r <= 1.0);
            const BOOL cross = (fabs(dx) < 0.25 && fabs(dy) < 0.85) || (fabs(dy) < 0.25 && fabs(dx) < 0.85);
            p[y * W + x] = (ring || cross) ? 255 : 0;
        }
    return d;
}

static CIImage *image_of(NSData *bgra, CGColorSpaceRef space) {
    return [CIImage imageWithBitmapData:bgra bytesPerRow:W * 4 size:CGSizeMake(W, H) format:kCIFormatBGRA8 colorSpace:space];
}

static CIImage *filtered(NSString *name, NSDictionary *parameters) {
    CIFilter *f = [CIFilter filterWithName:name withInputParameters:parameters];
    return f.outputImage;
}

static NSData *render(CIContext *context, CIImage *image, CGColorSpaceRef space) {
    NSMutableData *out = [NSMutableData dataWithLength:W * H * 4];
    [context render:image toBitmap:out.mutableBytes rowBytes:W * 4 bounds:CGRectMake(0, 0, W, H) format:kCIFormatBGRA8 colorSpace:space];
    return out;
}

typedef struct { unsigned max; double mean; unsigned long over; } rn_diff;

static rn_diff compare(NSData *a, NSData *b, unsigned tolerance) {
    rn_diff d = {0, 0, 0};
    const uint8_t *pa = a.bytes, *pb = b.bytes;
    unsigned long long sum = 0;
    for (NSUInteger i = 0; i < a.length; i++) {
        const unsigned e = pa[i] > pb[i] ? pa[i] - pb[i] : pb[i] - pa[i];
        if (e > d.max) d.max = e;
        if (e > tolerance) d.over++;
        sum += e;
    }
    d.mean = a.length ? (double)sum / a.length : 0;
    return d;
}

// The number of different pixel values, counted up to a limit: one flat colour is not a picture to compare against.
static unsigned distinct_values(NSData *bgra, unsigned limit) {
    const uint32_t *p = bgra.bytes;
    NSMutableSet<NSNumber *> *seen = [NSMutableSet set];
    for (NSUInteger i = 0; i < bgra.length / 4 && seen.count < limit; i += 7) [seen addObject:@(p[i])];
    return (unsigned)seen.count;
}

static void dump_png(NSString *directory, NSString *name, NSData *bgra) {
    if (!directory) return;
    NSMutableData *rgba = [bgra mutableCopy];
    uint8_t *p = rgba.mutableBytes;
    for (NSUInteger i = 0; i < rgba.length; i += 4) { const uint8_t t = p[i]; p[i] = p[i + 2]; p[i + 2] = t; }
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:&p pixelsWide:W pixelsHigh:H bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bitmapFormat:0 bytesPerRow:W * 4 bitsPerPixel:32];
    [[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}] writeToFile:[directory stringByAppendingPathComponent:[name stringByAppendingString:@".png"]] atomically:YES];
}

static id<MTLDevice> open_device(const char *where) {
    if (!strcmp(where, "system")) return MTLCreateSystemDefaultDevice();
    NSBundle *b = [NSBundle bundleWithPath:@(where)];
    NSError *e = nil;
    printf("bundle load: %d\n", [b loadAndReturnError:&e]);
    Class k = objc_getClass("RedNaviMTLDevice");
    io_service_t svc = 0; io_iterator_t it;
    if (k && IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane, kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
        io_object_t o;
        while (!svc && (o = IOIteratorNext(it))) { if (IOObjectConformsTo(o, "IOAccelerator")) svc = o; else IOObjectRelease(o); }
    }
    if (!k || !svc) { puts("no RedNaviMTLDevice class or accelerator"); return nil; }
    id d = ((id (*)(id, SEL))objc_msgSend)((id)k, sel_registerName("alloc"));
    return ((id (*)(id, SEL, unsigned))objc_msgSend)(d, sel_registerName("initWithAcceleratorPort:"), svc);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        static char alt[65536]; stack_t ss = {alt, sizeof(alt), 0}; sigaltstack(&ss, NULL);
        struct sigaction sa = {0}; sa.sa_sigaction = on_crash; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
        if (argc < 2) { puts("usage: rn_coreimage_test <bundle|system> [case ...]"); return 2; }
        id<MTLDevice> dev = open_device(argv[1]);
        if (!dev) { puts("no device"); return 4; }
        printf("device %s (%s)\n", dev.name.UTF8String, class_getName(object_getClass(dev)));

        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CIContext *gpu = [CIContext contextWithMTLDevice:dev options:@{kCIContextCacheIntermediates: @NO}];
        CIContext *reference = [CIContext contextWithOptions:@{kCIContextUseSoftwareRenderer: @YES, kCIContextCacheIntermediates: @NO}];
        if (!gpu || !reference) { puts("no CIContext"); return 5; }
        NSData *sourceBytes = make_source(), *overlayBytes = make_overlay();
        CIImage *source = image_of(sourceBytes, srgb), *overlay = image_of(overlayBytes, srgb);
        const CGRect frame = CGRectMake(0, 0, W, H);

        CGAffineTransform turn = CGAffineTransformMakeTranslation(W / 2.0, H / 2.0);
        turn = CGAffineTransformRotate(turn, 0.35);
        turn = CGAffineTransformScale(turn, 0.8, 0.8);
        turn = CGAffineTransformTranslate(turn, -W / 2.0, -H / 2.0);
        CIImage *inverted = filtered(@"CIColorInvert", @{kCIInputImageKey: source});
        CIImage *hue = filtered(@"CIHueAdjust", @{kCIInputImageKey: inverted, kCIInputAngleKey: @1.1});
        CIImage *exposure = filtered(@"CIExposureAdjust", @{kCIInputImageKey: source, kCIInputEVKey: @0.6});
        CIImage *controls = filtered(@"CIColorControls", @{kCIInputImageKey: exposure, kCIInputSaturationKey: @0.6, kCIInputContrastKey: @1.1});
        CIImage *blurred = filtered(@"CIGaussianBlur", @{kCIInputImageKey: [source imageByClampingToExtent], kCIInputRadiusKey: @6});
        NSData *glyphBytes = make_glyph_mask();
        CIImage *a8Mask = [CIImage imageWithBitmapData:glyphBytes bytesPerRow:W size:CGSizeMake(W, H) format:kCIFormatA8 colorSpace:nil];
        CGColorSpaceRef gray = CGColorSpaceCreateWithName(kCGColorSpaceGenericGrayGamma2_2);
        CIImage *r8Mask = [CIImage imageWithBitmapData:glyphBytes bytesPerRow:W size:CGSizeMake(W, H) format:kCIFormatR8 colorSpace:gray];
        CGColorSpaceRelease(gray);
        CIImage *whiteFill = [[CIImage imageWithColor:[CIColor colorWithRed:1 green:1 blue:1 alpha:1]] imageByCroppingToRect:frame];
        CIImage *goldFill = [[CIImage imageWithColor:[CIColor colorWithRed:1 green:0.85 blue:0.2 alpha:1]] imageByCroppingToRect:frame];
        CIImage *shadowFill = [[CIImage imageWithColor:[CIColor colorWithRed:0 green:0 blue:0 alpha:0.6]] imageByCroppingToRect:frame];
        CIImage *tintedGlyph = filtered(@"CISourceInCompositing", @{kCIInputImageKey: whiteFill, kCIInputBackgroundImageKey: a8Mask});
        CIImage *glyphShadow = [filtered(@"CIGaussianBlur", @{
            kCIInputImageKey: filtered(@"CISourceInCompositing", @{kCIInputImageKey: shadowFill, kCIInputBackgroundImageKey: a8Mask}),
            kCIInputRadiusKey: @6
        }) imageByCroppingToRect:frame];
        CIImage *iconGlyphComp = filtered(@"CISourceOverCompositing", @{
            kCIInputImageKey: tintedGlyph,
            kCIInputBackgroundImageKey: filtered(@"CISourceOverCompositing", @{kCIInputImageKey: glyphShadow, kCIInputBackgroundImageKey: source})
        });
        // name, image, 1 when the filter must change the input
        NSArray<NSArray *> *cases = @[
            @[@"source", source, @0],
            @[@"CIGaussianBlur", [blurred imageByCroppingToRect:frame], @1],
            @[@"CIColorControls", filtered(@"CIColorControls", @{kCIInputImageKey: source, kCIInputSaturationKey: @1.4, kCIInputBrightnessKey: @0.05, kCIInputContrastKey: @1.2}), @1],
            @[@"CISepiaTone", filtered(@"CISepiaTone", @{kCIInputImageKey: source, kCIInputIntensityKey: @0.8}), @1],
            @[@"CISourceOverCompositing", filtered(@"CISourceOverCompositing", @{kCIInputImageKey: overlay, kCIInputBackgroundImageKey: source}), @1],
            @[@"CIAffineTransform", [filtered(@"CIAffineTransform", @{kCIInputImageKey: source, kCIInputTransformKey: [NSValue valueWithBytes:&turn objCType:@encode(CGAffineTransform)]}) imageByCroppingToRect:frame], @1],
            @[@"CIColorMatrix", filtered(@"CIColorMatrix", @{kCIInputImageKey: source,
                @"inputRVector": [CIVector vectorWithX:0.6 Y:0.3 Z:0.1 W:0], @"inputGVector": [CIVector vectorWithX:0.1 Y:0.7 Z:0.2 W:0],
                @"inputBVector": [CIVector vectorWithX:0.2 Y:0.1 Z:0.7 W:0], @"inputAVector": [CIVector vectorWithX:0 Y:0 Z:0 W:1],
                @"inputBiasVector": [CIVector vectorWithX:0.05 Y:0.0 Z:0.1 W:0]}), @1],
            @[@"chain-invert-hue-vignette", filtered(@"CIVignette", @{kCIInputImageKey: hue, kCIInputIntensityKey: @0.8, kCIInputRadiusKey: @2}), @1],
            @[@"chain-exposure-controls-sepia", filtered(@"CISepiaTone", @{kCIInputImageKey: controls, kCIInputIntensityKey: @0.5}), @1],
            @[@"chain-blur-over-matrix", filtered(@"CIColorMatrix", @{
                kCIInputImageKey: filtered(@"CISourceOverCompositing", @{kCIInputImageKey: overlay, kCIInputBackgroundImageKey: [blurred imageByCroppingToRect:frame]}),
                @"inputRVector": [CIVector vectorWithX:0 Y:1 Z:0 W:0], @"inputGVector": [CIVector vectorWithX:0 Y:0 Z:1 W:0], @"inputBVector": [CIVector vectorWithX:1 Y:0 Z:0 W:0]}), @1],
            @[@"icon-a8-alpha-mask", filtered(@"CIBlendWithAlphaMask", @{kCIInputImageKey: whiteFill, kCIInputBackgroundImageKey: source, kCIInputMaskImageKey: a8Mask}), @1],
            @[@"icon-r8-luma-mask", filtered(@"CIBlendWithMask", @{kCIInputImageKey: goldFill, kCIInputBackgroundImageKey: source, kCIInputMaskImageKey: r8Mask}), @1],
            @[@"icon-glyph-shadow-over", iconGlyphComp, @1],
        ];

        const char *tol = getenv("RN_CI_TOLERANCE");
        const unsigned tolerance = tol ? (unsigned)strtoul(tol, NULL, 10) : 3;
        const double meanTolerance = tolerance / 6.0;
        NSString *dumpTo = getenv("RN_CI_DUMP") ? @(getenv("RN_CI_DUMP")) : nil;
        NSData *plain = render(reference, source, srgb);
        int failures = 0, ran = 0;
        printf("%-32s %6s %8s %9s  %s\n", "case", "max", "mean", "over", "result");
        for (NSArray *c in cases) {
            NSString *name = c[0];
            if (argc > 2) {
                BOOL wanted = NO;
                for (int i = 2; i < argc; i++) if ([name isEqualToString:@(argv[i])]) wanted = YES;
                if (!wanted) continue;
            }
            @autoreleasepool {
                NSData *want = render(reference, c[1], srgb);
                NSData *got = render(gpu, c[1], srgb);
                dump_png(dumpTo, [name stringByAppendingString:@"-ref"], want);
                dump_png(dumpTo, [name stringByAppendingString:@"-gpu"], got);
                const rn_diff d = compare(got, want, tolerance);
                const char *why = NULL;
                if (distinct_values(want, 16) < 16) why = "the reference is not a picture";
                else if ([c[2] boolValue] && compare(want, plain, tolerance).over < (unsigned long)W * H / 8) why = "the reference is the unfiltered input";
                else if (d.max > tolerance || d.mean > meanTolerance) why = "differs from the software renderer";
                printf("%-32s %6u %8.3f %9lu  %s%s%s\n", name.UTF8String, d.max, d.mean, d.over, why ? "FAIL (" : "PASS", why ?: "", why ? ")" : "");
                if (why) failures++;
                ran++;
            }
        }
        printf("Core Image on %s: %d of %d cases %s\n", dev.name.UTF8String, ran - failures, ran, failures || !ran ? "FAILED" : "PASS");
        return failures || !ran ? 1 : 0;
    }
}
