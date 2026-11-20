#import "ca_dynamic_scene.h"

#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

enum { width = 256, height = 192, rowBytes = width * 4, layerCount = 4 };
static const CGBitmapInfo bitmapInfo = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;

typedef struct {
    CGRect rect;
    CGFloat radius;
    CGFloat rgba[4];
    BOOL hidden;
    unsigned icon;
} SceneLayer;

static void scene_at_frame(unsigned frame, SceneLayer layers[layerCount]) {
    const unsigned motion = frame % 40;
    layers[0] = (SceneLayer){CGRectMake(19 + 2 * motion, 22 + frame % 5, 32 + 2 * (frame % 5), 32), 16,
                             {0, 1, 0, 1}, frame % 17 >= 15};
    layers[1] = (SceneLayer){CGRectMake(89 - motion, 33 + frame % 7, 36, 36), 18,
                             {1, 0, 0, 1}, frame % 19 == 0};
    layers[2] = (SceneLayer){CGRectMake(17 + 3 * motion, 77 + frame % 9, 54, 46 + 2 * (frame % 4)), 12,
                             {0, 0, 0, 0}, frame % 13 >= 11, 1 + (frame / 6) % 2};
    layers[3] = (SceneLayer){CGRectMake(139 - motion, 98 + frame % 4, 68, 40), 14,
                             {0, 0, 0, 0}, frame % 23 == 0, 2};
}

static void set_fill(CGContextRef context, CGColorSpaceRef space, const CGFloat rgba[4]) {
    CGColorRef color = CGColorCreate(space, rgba);
    CGContextSetFillColorWithColor(context, color);
    CGColorRelease(color);
}

static CGImageRef icon_image(CGColorSpaceRef space, const CGFloat rgba[4]) {
    // A uniformly translucent image makes clipped pixels and source-over math
    // independently predictable even when CoreAnimation resizes the layer.
    CGContextRef context = CGBitmapContextCreate(NULL, 16, 16, 8, 0, space, bitmapInfo);
    if (!context) return NULL;
    set_fill(context, space, rgba);
    CGContextFillRect(context, CGRectMake(0, 0, 16, 16));
    CGImageRef image = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    return image;
}

static void reference_frame(CGContextRef context, CGColorSpaceRef space, const SceneLayer *layers,
                            const CGFloat icons[2][4]) {
    set_fill(context, space, (CGFloat[]){0, 0, 0, 1});
    CGContextFillRect(context, CGRectMake(0, 0, width, height));
    for (unsigned i = 0; i < layerCount; i++) {
        const SceneLayer layer = layers[i];
        if (layer.hidden) continue;
        const CGFloat *rgba = layer.icon ? icons[layer.icon - 1] : layer.rgba;
        set_fill(context, space, rgba);
        CGPathRef rounded = CGPathCreateWithRoundedRect(layer.rect, layer.radius, layer.radius, NULL);
        CGContextAddPath(context, rounded);
        CGContextFillPath(context);
        CGPathRelease(rounded);
    }
}

static CGRect damage_rect(const SceneLayer *oldLayers, const SceneLayer *layers) {
    CGRect damage = CGRectNull;
    for (unsigned i = 0; i < layerCount; i++) {
        if (!oldLayers[i].hidden) damage = CGRectUnion(damage, oldLayers[i].rect);
        if (!layers[i].hidden) damage = CGRectUnion(damage, layers[i].rect);
    }
    return CGRectIntersection(CGRectMake(0, 0, width, height), CGRectInset(damage, -2, -2));
}

typedef struct {
    unsigned wrong, outside, vacated, maxDelta;
    int firstX, firstY;
} Difference;

static Difference compare_frame(const uint8_t *actual, size_t pitch, const uint8_t *expected,
                                const uint8_t *previous, uint8_t *diff) {
    Difference result = {.firstX = -1, .firstY = -1};
    for (int y = 0; y < height; y++) for (int x = 0; x < width; x++) {
        const uint8_t *a = actual + y * pitch + 4 * x;
        const uint8_t *e = expected + y * rowBytes + 4 * x;
        unsigned delta = 0;
        BOOL covered = NO;
        uint8_t low[3] = {e[0], e[1], e[2]}, high[3] = {e[0], e[1], e[2]};
        for (int j = MAX(0, y - 1); j <= MIN(height - 1, y + 1); j++)
            for (int i = MAX(0, x - 1); i <= MIN(width - 1, x + 1); i++) {
                const uint8_t *p = expected + j * rowBytes + 4 * i;
                for (unsigned c = 0; c < 3; c++) {
                    covered |= p[c] != 0;
                    low[c] = MIN(low[c], p[c]);
                    high[c] = MAX(high[c], p[c]);
                }
            }
        // Allow rounding in solid areas. At a one-pixel coverage edge, allow
        // interpolation within the reference neighborhood. Clear space beyond
        // that band and the alpha of the opaque destination stay checked.
        BOOL wrong = a[3] != e[3];
        for (unsigned c = 0; c < 3; c++) {
            delta = MAX(delta, (unsigned)abs((int)a[c] - e[c]));
            const int tolerance = covered ? 3 : 0;
            wrong |= a[c] < low[c] - tolerance || a[c] > high[c] + tolerance;
        }
        result.maxDelta = MAX(result.maxDelta, delta);
        if (wrong) {
            if (!result.wrong) { result.firstX = x; result.firstY = y; }
            result.wrong++;
            if (!covered && (a[0] || a[1] || a[2])) {
                const uint8_t *old = previous + y * rowBytes + 4 * x;
                result.outside++;
                result.vacated += old[0] || old[1] || old[2];
            }
        }
        uint8_t *d = diff + y * rowBytes + 4 * x;
        d[0] = d[1] = 0;
        d[2] = wrong ? 255 : 0;
        d[3] = 255;
    }
    return result;
}

static BOOL write_png(NSString *path, const uint8_t *pixels, size_t pitch, CGColorSpaceRef space) {
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, pixels, pitch * height, NULL);
    if (!provider) return NO;
    CGImageRef image = CGImageCreate(width, height, 8, 32, pitch, space, bitmapInfo, provider,
                                     NULL, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    if (!image) return NO;
    CGImageDestinationRef file = CGImageDestinationCreateWithURL(
        (__bridge CFURLRef)[NSURL fileURLWithPath:path], CFSTR("public.png"), 1, NULL);
    if (file) CGImageDestinationAddImage(file, image, NULL);
    const BOOL wrote = file && CGImageDestinationFinalize(file);
    if (file) CFRelease(file);
    CGImageRelease(image);
    return wrote;
}

int rn_ca_dynamic_scene(id<MTLDevice> device, id<MTLCommandQueue> queue, NSString *output) {
    unsigned frameCount = 120;
    const char *frames = getenv("RN_DYNAMIC_UI_FRAMES");
    char extra;
    if (frames && (sscanf(frames, "%u%c", &frameCount, &extra) != 1 || frameCount < 100 || frameCount > 10000)) {
        fputs("RN_DYNAMIC_UI_FRAMES must be 100–10000\n", stderr);
        return 2;
    }
    unsigned evidenceFrame = frameCount - 1;
    const char *evidence = getenv("RN_DYNAMIC_UI_SAVE_FRAME");
    if (evidence && (sscanf(evidence, "%u%c", &evidenceFrame, &extra) != 1 || evidenceFrame >= frameCount)) {
        fputs("RN_DYNAMIC_UI_SAVE_FRAME must name a frame in the run\n", stderr);
        return 2;
    }
    if (!queue) return 5;
    id surfaceOwner = CFBridgingRelease(IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(width),
        (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4,
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(rowBytes),
        (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241)
    }));
    if (!surfaceOwner) return 5;
    __attribute__((objc_precise_lifetime)) id retainedSurface = surfaceOwner;
    IOSurfaceRef surface = (__bridge IOSurfaceRef)retainedSurface;
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:width height:height mipmapped:NO];
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> target = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
    CARenderer *renderer = target ? [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: queue}] : nil;
    if (!renderer) return 6;

    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!space) return 7;
    CGContextRef reference = CGBitmapContextCreate(NULL, width, height, 8, rowBytes, space, bitmapInfo);
    NSMutableData *diff = [NSMutableData dataWithLength:rowBytes * height];
    NSMutableData *previousReference = [NSMutableData dataWithLength:rowBytes * height];
    const CGFloat colors[2][4] = {{0, 0, 1, 0.5}, {0, 1, 1, 0.75}};
    id blue = CFBridgingRelease(icon_image(space, colors[0]));
    id cyan = CFBridgingRelease(icon_image(space, colors[1]));
    if (!reference || !diff || !previousReference || !blue || !cyan) {
        if (reference) CGContextRelease(reference);
        CGColorSpaceRelease(space);
        return 7;
    }
    CGContextTranslateCTM(reference, 0, height);
    CGContextScaleCTM(reference, 1, -1);
    NSArray *icons = @[blue, cyan];
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, width, height);
    CGColorRef black = CGColorCreate(space, (CGFloat[]){0, 0, 0, 1});
    root.backgroundColor = black;
    CGColorRelease(black);
    CALayer *views[layerCount];
    for (unsigned i = 0; i < layerCount; i++) {
        views[i] = [CALayer layer];
        [root addSublayer:views[i]];
    }
    renderer.layer = root;
    renderer.bounds = root.bounds;

    const BOOL full = getenv("RN_DYNAMIC_FULL_DAMAGE") != NULL;
    NSString *prefix = [output stringByDeletingPathExtension];
    SceneLayer previous[layerCount] = {0};
    unsigned failed = 0, firstFailure = frameCount;
    uint64_t wrong = 0, outside = 0, vacated = 0;
    unsigned over30 = 0, over60 = 0;
    double worstMs = 0;
    int status = 0;
    for (unsigned f = 0; f < frameCount; f++) @autoreleasepool {
        SceneLayer scene[layerCount];
        scene_at_frame(f, scene);
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        for (unsigned i = 0; i < layerCount; i++) {
            const SceneLayer layer = scene[i];
            CALayer *view = views[i];
            view.frame = layer.rect;
            view.cornerRadius = layer.radius;
            view.hidden = layer.hidden;
            if (layer.icon) {
                view.masksToBounds = YES;
                view.contents = icons[layer.icon - 1];
            } else {
                CGColorRef color = CGColorCreate(space, layer.rgba);
                view.backgroundColor = color;
                CGColorRelease(color);
            }
        }
        [CATransaction commit];
        [CATransaction flush];

        printf("dynamic frame %u begin\n", f);
        const CFTimeInterval start = CACurrentMediaTime();
        [renderer beginFrameAtTime:start timeStamp:NULL];
        [renderer addUpdateRect:!f || full ? renderer.bounds : damage_rect(previous, scene)];
        [renderer render];
        [renderer endFrame];
        id<MTLCommandBuffer> finished = [queue commandBuffer];
        [finished commit];
        [finished waitUntilCompleted];
        const double ms = (CACurrentMediaTime() - start) * 1000.0;
        if (f >= 12) {
            over30 += ms > 1000.0 / 30;
            over60 += ms > 1000.0 / 60;
            worstMs = MAX(worstMs, ms);
        }
        if (finished.status != MTLCommandBufferStatusCompleted ||
            IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) {
            fprintf(stderr, "frame %u: queue drain or IOSurface lock failed (%s)\n",
                    f, finished.error.localizedDescription.UTF8String ?: "no command error");
            status = 7;
            break;
        }

        reference_frame(reference, space, scene, colors);
        const uint8_t *expected = CGBitmapContextGetData(reference);
        const uint8_t *actual = IOSurfaceGetBaseAddress(surface);
        const size_t pitch = IOSurfaceGetBytesPerRow(surface);
        if (!actual || pitch < rowBytes) {
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
            fprintf(stderr, "frame %u: invalid IOSurface layout\n", f);
            status = 7;
            break;
        }
        Difference result = compare_frame(actual, pitch, expected, previousReference.bytes, diff.mutableBytes);
        printf("dynamic frame %u wrong=%u outside=%u vacated=%u first=%d,%d max_delta=%u render_ms=%.3f\n",
               f, result.wrong, result.outside, result.vacated, result.firstX, result.firstY, result.maxDelta, ms);
        memcpy(previousReference.mutableBytes, expected, previousReference.length);
        wrong += result.wrong;
        outside += result.outside;
        vacated += result.vacated;
        if (result.wrong) failed++;
        if ((result.wrong && firstFailure == frameCount) || f == evidenceFrame) {
            const BOOL first = result.wrong && firstFailure == frameCount;
            if (first) firstFailure = f;
            NSString *tag = first && f != evidenceFrame ? [NSString stringWithFormat:@"-first-%03u", f] : @"";
            status = write_png([NSString stringWithFormat:@"%@%@.png", prefix, tag], actual, pitch, space) &&
                     write_png([NSString stringWithFormat:@"%@%@-reference.png", prefix, tag], expected, rowBytes, space) &&
                     write_png([NSString stringWithFormat:@"%@%@-diff.png", prefix, tag], diff.bytes, rowBytes, space) ? 0 : 8;
        }
        if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) status = 7;
        if (status) break;
        memcpy(previous, scene, sizeof(previous));
    }
    CGContextRelease(reference);
    CGColorSpaceRelease(space);
    if (status) return status;
    printf("dynamic %u frames: %u failed, %llu wrong pixels, %llu outside coverage, %llu in vacated pixels, first_failure=%d\n",
           frameCount, failed, wrong, outside, vacated, firstFailure == frameCount ? -1 : (int)firstFailure);
    printf("dynamic steady frames: %u over 30 FPS budget, %u over 60 FPS budget, max %.3f ms\n",
           over30, over60, worstMs);
    return failed ? 1 : 0;
}
