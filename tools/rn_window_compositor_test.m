// SPDX-License-Identifier: BSD-3-Clause
#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CATransaction.h>
// The capture is from the window server's composed window. Physical display
// output and which graphics path WindowServer uses require separate evidence.

static void pumpEvents(void) {
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.016]];
}

// Read an interior pixel in each half of the composed window. BGRA drawable
// clears use primary colours so the assertion tolerates display colour conversion.
static BOOL readPixels(CGImageRef image, unsigned char pixels[2][4]) {
    if (!image || CGImageGetWidth(image) < 2 || CGImageGetHeight(image) < 2) return NO;
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(pixels, 2, 1, 8, 8, color, kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(color);
    if (!context) return NO;
    CGContextSetInterpolationQuality(context, kCGInterpolationNone);
    CGContextDrawImage(context, CGRectMake(0, 0, 2, 1), image);
    CGContextRelease(context);
    return YES;
}

static BOOL primary(const unsigned char pixel[4], unsigned channel) {
    return pixel[channel] > 170 && pixel[(channel + 1) % 3] < 85 &&
        pixel[(channel + 2) % 3] < 85 && pixel[3] > 230;
}

static BOOL waitForPixels(NSWindow *window, NSSize size, unsigned expected) {
    const NSTimeInterval deadline = NSProcessInfo.processInfo.systemUptime + 2;
    unsigned char pixels[2][4] = {{0}};
    do {
        pumpEvents();
        CGImageRef image = CGWindowListCreateImage(CGRectNull, kCGWindowListOptionIncludingWindow,
            (CGWindowID)window.windowNumber, kCGWindowImageBoundsIgnoreFraming);
        const CGFloat scale = window.backingScaleFactor;
        const BOOL read = image && CGImageGetWidth(image) == (size_t)round(size.width * scale) &&
            CGImageGetHeight(image) == (size_t)round(size.height * scale) && readPixels(image, pixels);
        if (image) CGImageRelease(image);
        if (read && primary(pixels[0], expected) && primary(pixels[1], 2)) return YES;
    } while (NSProcessInfo.processInfo.systemUptime < deadline);
    fprintf(stderr, "Window capture mismatch: expected channel %u and blue control, got (%u,%u,%u,%u) and (%u,%u,%u,%u)\n",
        expected, pixels[0][0], pixels[0][1], pixels[0][2], pixels[0][3],
        pixels[1][0], pixels[1][1], pixels[1][2], pixels[1][3]);
    return NO;
}

static BOOL presentColor(CAMetalLayer *layer, id<MTLCommandQueue> queue, unsigned channel) {
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    if (!drawable || !command) return NO;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(channel == 0, channel == 1, 0, 1);
    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return NO;
    [encoder endEncoding];
    [command presentDrawable:drawable];
    [command commit];
    const NSTimeInterval deadline = NSProcessInfo.processInfo.systemUptime + 3;
    while (command.status < MTLCommandBufferStatusCompleted && NSProcessInfo.processInfo.systemUptime < deadline)
        pumpEvents();
    if (command.status == MTLCommandBufferStatusCompleted) return YES;
    fprintf(stderr, "Metal command status %ld: %s\n", (long)command.status,
        command.error.localizedDescription.UTF8String ?: "completion deadline exceeded");
    return NO;
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSScreen *screen = NSScreen.mainScreen;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!screen || !queue) { fprintf(stderr, "No GUI display or default Metal command queue\n"); return 2; }

        NSRect visible = screen.visibleFrame;
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMidX(visible) - 180, NSMidY(visible) - 110, 360, 220)
            styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.hasShadow = NO;
        window.opaque = YES;
        NSView *content = window.contentView;
        content.wantsLayer = YES;
        CALayer *control = [CALayer layer];
        control.backgroundColor = NSColor.blueColor.CGColor;
        [content.layer addSublayer:control];
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        layer.colorspace = color;
        CGColorSpaceRelease(color);
        layer.allowsNextDrawableTimeout = YES;
        [content.layer addSublayer:layer];
        [window orderFrontRegardless];
        printf("Rendering with default Metal device %s, window %ld\n", device.name.UTF8String, (long)window.windowNumber);

        const NSSize sizes[] = {{360, 220}, {480, 260}};
        for (unsigned phase = 0; phase < sizeof(sizes) / sizeof(sizes[0]); phase++) {
            [window setContentSize:sizes[phase]];
            const CGFloat half = sizes[phase].width / 2;
            const CGFloat scale = window.backingScaleFactor;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            layer.frame = CGRectMake(0, 0, half, sizes[phase].height);
            layer.contentsScale = scale;
            layer.drawableSize = CGSizeMake(half * scale, sizes[phase].height * scale);
            control.frame = CGRectMake(half, 0, half, sizes[phase].height);
            [CATransaction commit];
            for (unsigned frame = 0; frame < 4; frame++) {
                const unsigned channel = frame % 2;
                if (!presentColor(layer, queue, channel) || !waitForPixels(window, sizes[phase], channel)) {
                    fprintf(stderr, "FAIL at %.0fx%.0f frame %u\n", sizes[phase].width, sizes[phase].height, frame);
                    [window orderOut:nil];
                    return 1;
                }
            }
            printf("PASS %.0fx%.0f: four presented frames matched WindowServer capture\n",
                sizes[phase].width, sizes[phase].height);
        }
        [window orderOut:nil];
    }
    return 0;
}
