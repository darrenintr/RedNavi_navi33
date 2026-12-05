// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Live desktop animation pacing probe for the RedNavi display path.
//
// Two workloads, both shown in a real window of the logged-in session:
//
//   --mode ca     Core Animation animations that the render server evaluates (the application
//                 commits once and then idles). WindowServer has to compose a new frame on every
//                 vertical blank, which is what Dock, Mission Control and window animations do.
//   --mode metal  A CAMetalLayer client that presents one drawable per display refresh and records
//                 the presented time WindowServer reports for each drawable.
//   --mode surface  A client that draws every frame on the CPU into an IOSurface and hands it to
//                 Core Animation as layer contents, the way a software-rendering browser or a
//                 CoreGraphics view does. WindowServer has to take in a changed surface of the
//                 size of the window on every vertical blank.
//   --mode offscreen  The layer tree of --mode ca rendered by a CARenderer of this process into a
//                 private texture of the given plug-in bundle, one frame per simulated refresh,
//                 with no window and no WindowServer. It measures what a frame of that animation
//                 costs in the plug-in under test (frame time percentiles and the 1% low).
//
// Around either workload the probe samples the scanout statistics of the kernel driver
// (navi33-scan-takeover, navi33-dcn-vbl-irq and, when the kernel publishes it, the exact
// per-vblank presentation record navi33-present-pacing) and prints the deltas. The kernel
// histogram counts intervals between flip submissions of WindowServer; the presentation record
// counts scanned-out frames per vertical blank and is the on-glass truth.
//
//   make build/Release/rn_anim_pacing
//   build/Release/rn_anim_pacing --mode ca --seconds 10 [--size 1280x720] [--layers 24] [--blur] [--backdrop]
//   build/Release/rn_anim_pacing --mode metal --seconds 10 [--bundle <RedNaviMTLDriver.bundle>]
//   build/Release/rn_anim_pacing --mode surface --seconds 10 [--size 1920x1080]
//   RN_METAL_COMPUTE=1 build/Release/rn_anim_pacing --mode offscreen --frames 600 --size 1920x1080 --layers 64 \
//       [--paced] --bundle build/Release/Offscreen/RedNaviMTLDriver.bundle
// --paced releases one frame per refresh (RN_ANIM_REFRESH_HZ, 100 by default) instead of rendering
// back to back, so the card idles between frames as it does under a display link.
//
// RN_ANIM_MIN_FPS_1PCT=<n> makes the probe fail when the measured 1% low is below n.
#import <Cocoa/Cocoa.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <mach/mach_time.h>
#include <stdatomic.h>

typedef struct {
    BOOL valid;
    uint64_t hostNs;
    uint64_t latched, requests, superseded, presentMisses, leaseMisses, reusedFlips, asyncFallbacks;
    uint64_t hist[5];
    uint64_t animMaxUs;
    uint64_t vblIrqs;
    uint64_t govTransitions, govTier, govTargetMhz;
    BOOL pacingValid;
    uint64_t pacingVblanks, pacingNewFrames, pacingRepeat1, pacingRepeat2, pacingRepeat3Plus, pacingMaxRepeat;
} KernelSample;

static uint64_t nowNs(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
static uint64_t threadCpuNs(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

static uint64_t dictU64(NSDictionary *d, NSString *key) {
    id v = d[key];
    return [v respondsToSelector:@selector(unsignedLongLongValue)] ? [v unsignedLongLongValue] : 0;
}

static KernelSample sampleKernel(void) {
    KernelSample s = {0};
    io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!probe) return s;
    NSDictionary *scan = CFBridgingRelease(IORegistryEntryCreateCFProperty(probe, CFSTR("navi33-scan-takeover"), kCFAllocatorDefault, 0));
    NSDictionary *vbl = CFBridgingRelease(IORegistryEntryCreateCFProperty(probe, CFSTR("navi33-dcn-vbl-irq"), kCFAllocatorDefault, 0));
    NSDictionary *pacing = CFBridgingRelease(IORegistryEntryCreateCFProperty(probe, CFSTR("navi33-present-pacing"), kCFAllocatorDefault, 0));
    NSDictionary *governor = CFBridgingRelease(IORegistryEntryCreateCFProperty(probe, CFSTR("navi33-smu-gov"), kCFAllocatorDefault, 0));
    IOObjectRelease(probe);
    s.hostNs = nowNs();
    if ([scan isKindOfClass:[NSDictionary class]]) {
        s.valid = YES;
        s.latched = dictU64(scan, @"latched");
        s.requests = dictU64(scan, @"requests");
        s.superseded = dictU64(scan, @"superseded");
        s.presentMisses = dictU64(scan, @"present_misses");
        s.leaseMisses = dictU64(scan, @"lease_misses");
        s.reusedFlips = dictU64(scan, @"reused_flips");
        s.asyncFallbacks = dictU64(scan, @"async_fallbacks");
        s.hist[0] = dictU64(scan, @"anim_le_10_5ms");
        s.hist[1] = dictU64(scan, @"anim_10_5_12ms");
        s.hist[2] = dictU64(scan, @"anim_12_16_7ms");
        s.hist[3] = dictU64(scan, @"anim_16_7_25ms");
        s.hist[4] = dictU64(scan, @"anim_gt_25ms");
        s.animMaxUs = dictU64(scan, @"anim_max_us");
    }
    if ([vbl isKindOfClass:[NSDictionary class]]) s.vblIrqs = dictU64(vbl, @"hw_vbl_irqs");
    if ([governor isKindOfClass:[NSDictionary class]]) {
        s.govTransitions = dictU64(governor, @"transitions");
        s.govTier = dictU64(governor, @"tier");
        s.govTargetMhz = dictU64(governor, @"target_mhz");
    }
    if ([pacing isKindOfClass:[NSDictionary class]]) {
        s.pacingValid = YES;
        s.pacingVblanks = dictU64(pacing, @"vblanks");
        s.pacingNewFrames = dictU64(pacing, @"new_frames");
        s.pacingRepeat1 = dictU64(pacing, @"repeat_1");
        s.pacingRepeat2 = dictU64(pacing, @"repeat_2");
        s.pacingRepeat3Plus = dictU64(pacing, @"repeat_3_plus");
        s.pacingMaxRepeat = dictU64(pacing, @"max_repeat");
    }
    return s;
}

// The GFXCLK soft maximum the clock governor of the kernel has applied (0: not published).
static unsigned governorSoftMaxMhz(void) {
    io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!probe) return 0;
    NSDictionary *governor = CFBridgingRelease(IORegistryEntryCreateCFProperty(probe, CFSTR("navi33-smu-gov"), kCFAllocatorDefault, 0));
    IOObjectRelease(probe);
    if (![governor isKindOfClass:[NSDictionary class]] || !dictU64(governor, @"enabled")) return 0;
    return (unsigned)dictU64(governor, @"target_mhz");
}

// The kernel publishes its counters at a bounded rate. Wait until the published "latched" value
// moves (or a short deadline passes) so that both ends of the window are fresh.
static KernelSample sampleKernelFresh(void) {
    KernelSample first = sampleKernel();
    const uint64_t deadline = nowNs() + 400000000ull;
    while (nowNs() < deadline) {
        usleep(20000);
        KernelSample next = sampleKernel();
        if (!next.valid || next.latched != first.latched) return next;
    }
    return sampleKernel();
}

static int compareDouble(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double percentile(double *sorted, size_t count, double p) {
    if (!count) return 0;
    size_t index = (size_t)((count * p + 99.999999) / 100.0);
    if (index < 1) index = 1;
    if (index > count) index = count;
    return sorted[index - 1];
}

static double reportKernel(KernelSample a, KernelSample b, double refreshHz) {
    if (!a.valid || !b.valid) {
        printf("kernel: scanout statistics are not published (no RedNaviProbe)\n");
        return 0;
    }
    const double seconds = (double)(b.hostNs - a.hostNs) / 1e9;
    static const char *const names[5] = {"<=10.5 ms", "10.5-12 ms", "12-16.7 ms", "16.7-25 ms", "25-50 ms"};
    static const double edges[5] = {10.5, 12.0, 16.7, 25.0, 50.0};
    uint64_t h[5], total = 0;
    for (int i = 0; i < 5; i++) { h[i] = b.hist[i] - a.hist[i]; total += h[i]; }
    printf("kernel: %.2f s, %.2f latched flips/s, %.2f vblank irqs/s, %llu submit intervals\n", seconds,
           (double)(b.latched - a.latched) / seconds, (double)(b.vblIrqs - a.vblIrqs) / seconds, total);
    for (int i = 0; i < 5; i++)
        printf("kernel:   submit interval %-11s %6llu  %6.2f%%\n", names[i], h[i], total ? 100.0 * (double)h[i] / (double)total : 0.0);
    printf("kernel:   superseded %llu, present_misses %llu, lease_misses %llu, reused_flips %llu, async_fallbacks %llu\n",
           b.superseded - a.superseded, b.presentMisses - a.presentMisses, b.leaseMisses - a.leaseMisses,
           b.reusedFlips - a.reusedFlips, b.asyncFallbacks - a.asyncFallbacks);
    printf("kernel:   GFXCLK governor transitions %llu (now tier %llu, soft max %llu MHz)\n",
           b.govTransitions - a.govTransitions, b.govTier, b.govTargetMhz);
    double low = 0;
    if (total) {
        uint64_t slow = 0;
        const uint64_t need = total / 100 ? total / 100 : 1;
        for (int i = 4; i >= 0; i--) {
            slow += h[i];
            if (slow >= need) { low = 1000.0 / edges[i]; break; }
        }
        printf("kernel:   submit-interval 1%% low is at least %.1f fps (bucket bound)\n", low);
    }
    if (a.pacingValid && b.pacingValid) {
        const uint64_t vblanks = b.pacingVblanks - a.pacingVblanks, fresh = b.pacingNewFrames - a.pacingNewFrames;
        const uint64_t r1 = b.pacingRepeat1 - a.pacingRepeat1, r2 = b.pacingRepeat2 - a.pacingRepeat2, r3 = b.pacingRepeat3Plus - a.pacingRepeat3Plus;
        printf("glass:  %llu vblanks, %llu new frames (%.2f fps on glass), frames held 2/3/4+ refreshes: %llu/%llu/%llu, longest hold now %llu\n",
               vblanks, fresh, (double)fresh / seconds, r1, r2, r3, b.pacingMaxRepeat);
        if (fresh) {
            // A frame held for k extra refreshes lasted (k + 1) periods. The 1% low is the rate of the
            // slowest 1% of the frames shown.
            const uint64_t need = fresh / 100 ? fresh / 100 : 1;
            const double period = refreshHz > 0 ? 1000.0 / refreshHz : 0;
            double glassLow = refreshHz;
            if (r3 >= need) glassLow = period > 0 ? 1000.0 / (period * 4) : 0;
            else if (r3 + r2 >= need) glassLow = period > 0 ? 1000.0 / (period * 3) : 0;
            else if (r3 + r2 + r1 >= need) glassLow = period > 0 ? 1000.0 / (period * 2) : 0;
            printf("glass:  1%% low %.1f fps at %.2f Hz\n", glassLow, refreshHz);
            low = glassLow;
        }
    }
    return low;
}

static _Atomic uint64_t gLinkCallbacks;
static CVReturn linkCallback(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *output,
                             CVOptionFlags in, CVOptionFlags *out, void *context) {
    (void)link; (void)now; (void)output; (void)in; (void)out; (void)context;
    atomic_fetch_add(&gLinkCallbacks, 1);
    return kCVReturnSuccess;
}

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

static void pump(double seconds) {
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

static void addServerAnimations(CALayer *root, unsigned layers, CGSize size) {
    for (unsigned i = 0; i < layers; i++) {
        CALayer *layer = [CALayer layer];
        const CGFloat w = 60 + (i % 5) * 22, h = 40 + (i % 4) * 18;
        const CGFloat y = (size.height - h) * ((i + 0.5) / layers);
        layer.frame = CGRectMake(0, y, w, h);
        layer.cornerRadius = 6 + i % 9;
        CGColorRef colour = CGColorCreateGenericRGB(0.25 + 0.75 * ((i * 37) % 100) / 100.0, 0.25 + 0.75 * ((i * 61) % 100) / 100.0,
                                                   0.25 + 0.75 * ((i * 83) % 100) / 100.0, 1);
        layer.backgroundColor = colour;
        CGColorRelease(colour);
        if (i % 3 == 0) { layer.shadowOpacity = 0.6f; layer.shadowRadius = 8; layer.shadowOffset = CGSizeMake(0, -3); }
        layer.opacity = 0.75f + 0.25f * (i % 2);
        [root addSublayer:layer];

        CABasicAnimation *move = [CABasicAnimation animationWithKeyPath:@"position.x"];
        move.fromValue = @(w / 2);
        move.toValue = @(size.width - w / 2);
        move.duration = 1.1 + 0.13 * (i % 7);
        move.autoreverses = YES;
        move.repeatCount = HUGE_VALF;
        move.timingFunction = [CAMediaTimingFunction functionWithName:kCAMediaTimingFunctionEaseInEaseOut];
        [layer addAnimation:move forKey:@"move"];
        if (i % 2) {
            CABasicAnimation *spin = [CABasicAnimation animationWithKeyPath:@"transform.rotation.z"];
            spin.fromValue = @0;
            spin.toValue = @(2 * M_PI);
            spin.duration = 2.0 + 0.2 * (i % 5);
            spin.repeatCount = HUGE_VALF;
            [layer addAnimation:spin forKey:@"spin"];
        }
        if (i % 4 == 0) {
            CABasicAnimation *fade = [CABasicAnimation animationWithKeyPath:@"opacity"];
            fade.fromValue = @1.0;
            fade.toValue = @0.35;
            fade.duration = 0.9;
            fade.autoreverses = YES;
            fade.repeatCount = HUGE_VALF;
            [layer addAnimation:fade forKey:@"fade"];
        }
    }
}

// One CPU-drawn frame: a background that changes every frame and a bar that moves, so that every
// row of the surface differs from the frame before it.
static void drawSoftwareFrame(IOSurfaceRef surface, unsigned frame) {
    if (IOSurfaceLock(surface, 0, NULL) != kIOReturnSuccess) return;
    uint32_t *base = IOSurfaceGetBaseAddress(surface);
    const size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface);
    const size_t pitch = IOSurfaceGetBytesPerRow(surface) / 4;
    const uint32_t shade = 0x20 + (frame % 64) * 2;
    const uint32_t background = 0xff000000u | (shade << 16) | (shade << 8) | (0x60 + (frame % 32));
    const size_t barWidth = width / 16 ? width / 16 : 1, barX = (frame * 9) % (width - barWidth + 1);
    for (size_t y = 0; y < height; y++) {
        uint32_t *row = base + y * pitch;
        memset_pattern4(row, &background, width * 4);
        const uint32_t bar = 0xff000000u | (uint32_t)((y * 255 / height) << 8) | 0xff;
        memset_pattern4(row + barX, &bar, barWidth * 4);
    }
    IOSurfaceUnlock(surface, 0, NULL);
}

// The animation of --mode ca without WindowServer: a CARenderer of this process draws the same layer
// tree into a private texture of the device under test, at the times a display of refreshHz would ask for.
static int runOffscreen(const char *bundlePath, unsigned width, unsigned height, unsigned layers, unsigned frames,
                        double refreshHz, BOOL paced, double *lowOut) {
    id<MTLDevice> device = deviceFromBundle(bundlePath);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!device || !queue) { fprintf(stderr, "no Metal device or command queue (RN_METAL_COMPUTE=1?)\n"); return 3; }
    printf("metal device: %s (%s)\n", device.name.UTF8String, class_getName(object_getClass(device)));
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:width height:height mipmapped:NO];
    descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:descriptor];
    if (!target) { fprintf(stderr, "no render target\n"); return 3; }
    CALayer *root = [CALayer layer];
    root.frame = CGRectMake(0, 0, width, height);
    root.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
    [CATransaction begin];
    addServerAnimations(root, layers, CGSizeMake(width, height));
    [CATransaction commit];
    CARenderer *renderer = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: queue}];
    if (!renderer) { fprintf(stderr, "no CARenderer\n"); return 3; }
    renderer.layer = root;
    renderer.bounds = root.frame;
    [CATransaction flush];
    const unsigned warmup = 30;
    double *frameMs = calloc(frames, sizeof(double));
    float *cpuMs = calloc(frames, sizeof(float));
    uint16_t *clockMhz = calloc(frames, sizeof(uint16_t));
    if (!frameMs || !cpuMs || !clockMhz) return 3;
    unsigned softMax = governorSoftMaxMhz();
    const CFTimeInterval base = CACurrentMediaTime();
    unsigned failed = 0, late = 0;
    double total = 0;
    const uint64_t periodNs = (uint64_t)(1e9 / refreshHz), epoch = nowNs();
    for (unsigned frame = 0; frame < warmup + frames; frame++) @autoreleasepool {
        if (paced) {
            // One frame per refresh, as a display link would ask for it: the card idles between frames,
            // which is the load the clock management of the driver sees on a desktop.
            const uint64_t release = epoch + (uint64_t)frame * periodNs, now = nowNs();
            if (now < release) {
                const uint64_t wait = release - now;
                struct timespec ts = {(time_t)(wait / 1000000000ull), (long)(wait % 1000000000ull)};
                nanosleep(&ts, NULL);
            } else if (frame >= warmup && now - release > periodNs) {
                late++;
            }
        }
        const uint64_t start = nowNs(), cpuStart = threadCpuNs();
        [renderer beginFrameAtTime:base + frame / refreshHz timeStamp:NULL];
        [renderer addUpdateRect:renderer.bounds];
        [renderer render];
        [renderer endFrame];
        id<MTLCommandBuffer> done = [queue commandBuffer];
        [done commit];
        [done waitUntilCompleted];
        if (done.status != MTLCommandBufferStatusCompleted) failed++;
        if (frame < warmup) continue;
        frameMs[frame - warmup] = (double)(nowNs() - start) / 1e6;
        cpuMs[frame - warmup] = (float)((double)(threadCpuNs() - cpuStart) / 1e6);
        total += frameMs[frame - warmup];
        // The clock the frames ran under, read between frames (a registry read is not frame time).
        if ((frame - warmup) % 25 == 24) softMax = governorSoftMaxMhz();
        clockMhz[frame - warmup] = (uint16_t)softMax;
    }
    // Frame time by the GFXCLK soft maximum of the governor, when one is running: a frame under a
    // capped clock is slower by about the ratio of the clocks.
    {
        unsigned seen[8], kinds = 0;
        for (unsigned i = 0; i < frames; i++) {
            unsigned k = 0;
            while (k < kinds && seen[k] != clockMhz[i]) k++;
            if (k == kinds && kinds < 8) seen[kinds++] = clockMhz[i];
        }
        double *bucket = calloc(frames, sizeof(double));
        for (unsigned k = 0; bucket && k < kinds && (kinds > 1 || seen[0]); k++) {
            unsigned count = 0;
            for (unsigned i = 0; i < frames; i++) if (clockMhz[i] == seen[k]) bucket[count++] = frameMs[i];
            qsort(bucket, count, sizeof(double), compareDouble);
            printf("offscreen:   governor soft max %4u MHz: %5u frames, p50 %.2f ms, p95 %.2f ms, p99 %.2f ms\n", seen[k], count,
                   percentile(bucket, count, 50), percentile(bucket, count, 95), percentile(bucket, count, 99));
        }
        free(bucket);
    }
    free(clockMhz);
    {
        double cpuTotal = 0;
        for (unsigned i = 0; i < frames; i++) cpuTotal += cpuMs[i];
        printf("offscreen:   rendering thread: %.2f ms of processor time per frame\n", cpuTotal / frames);
    }
    // The frames that missed a 100 Hz refresh, in the order they happened: a hitch that comes back at
    // a fixed distance has a periodic cause.
    {
        unsigned listed = 0;
        for (unsigned i = 0; i < frames && listed < 16; i++) {
            if (frameMs[i] <= 10.0) continue;
            // Wall time and the processor time of this thread: a frame that spent its time off the
            // processor was waiting (for the card, a lock or the scheduler), not working.
            printf("%s frame %u %.2f ms (cpu %.2f)", listed ? "," : "offscreen:   frames over 10 ms:", i, frameMs[i], cpuMs[i]);
            listed++;
        }
        if (listed) printf("\n");
    }
    free(cpuMs);
    qsort(frameMs, frames, sizeof(double), compareDouble);
    const double p99 = percentile(frameMs, frames, 99);
    unsigned over100 = 0, over120 = 0;
    for (unsigned i = 0; i < frames; i++) { over100 += frameMs[i] > 10.0; over120 += frameMs[i] > 1000.0 / 120.0; }
    if (paced) printf("offscreen: paced at %.2f Hz, %u frames released more than one period late\n", refreshHz, late);
    printf("offscreen: %ux%u, %u layers, %u frames, %u failed, mean %.2f ms (%.1f fps), p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms, "
           "1%% low %.1f fps, over 100/120 fps budget %u/%u\n", width, height, layers, frames, failed, total / frames, 1000.0 * frames / total,
           percentile(frameMs, frames, 50), percentile(frameMs, frames, 95), p99, frameMs[frames - 1], p99 > 0 ? 1000.0 / p99 : 0, over100, over120);
    *lowOut = p99 > 0 ? 1000.0 / p99 : 0;
    free(frameMs);
    return failed ? 1 : 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        const char *mode = "ca", *bundlePath = "system";
        double seconds = 10;
        unsigned width = 1280, height = 720, layers = 24, frames = 600;
        BOOL blur = NO, backdrop = NO, paced = NO;
        for (int i = 1; i < argc; i++) {
            const char *arg = argv[i], *value = i + 1 < argc ? argv[i + 1] : NULL;
            if (!strcmp(arg, "--mode") && value) { mode = value; i++; }
            else if (!strcmp(arg, "--seconds") && value) { seconds = atof(value); i++; }
            else if (!strcmp(arg, "--size") && value) { if (sscanf(value, "%ux%u", &width, &height) != 2) return 2; i++; }
            else if (!strcmp(arg, "--layers") && value) { layers = (unsigned)strtoul(value, NULL, 10); i++; }
            else if (!strcmp(arg, "--frames") && value) { frames = (unsigned)strtoul(value, NULL, 10); i++; }
            else if (!strcmp(arg, "--bundle") && value) { bundlePath = value; i++; }
            else if (!strcmp(arg, "--blur")) blur = YES;
            else if (!strcmp(arg, "--backdrop")) backdrop = YES;
            else if (!strcmp(arg, "--paced")) paced = YES;
            else {
                fprintf(stderr, "usage: rn_anim_pacing [--mode ca|metal|surface|offscreen] [--seconds N] [--frames N] [--size WxH] [--layers N] [--blur] [--backdrop] [--paced] [--bundle path|system]\n");
                return 2;
            }
        }
        const BOOL metal = !strcmp(mode, "metal"), software = !strcmp(mode, "surface"), offscreen = !strcmp(mode, "offscreen");
        // A measurement must not be shaped by App Nap or timer coalescing of a background process.
        id activity = getenv("RN_ANIM_NO_ACTIVITY") ? nil :
            [NSProcessInfo.processInfo beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical
                                                         reason:@"frame pacing measurement"];
        (void)activity;
        if (offscreen) {
            if (frames < 10 || frames > 100000 || width < 64 || height < 64 || width > 7680 || height > 4320 || layers > 512) {
                fprintf(stderr, "invalid arguments\n");
                return 2;
            }
            const char *rate = getenv("RN_ANIM_REFRESH_HZ");
            double low = 0;
            int result = runOffscreen(bundlePath, width, height, layers, frames, rate && atof(rate) > 0 ? atof(rate) : 100.0, paced, &low);
            const char *required = getenv("RN_ANIM_MIN_FPS_1PCT");
            if (required && low < atof(required)) {
                printf("FAIL: 1%% low %.1f fps is below the required %s fps\n", low, required);
                result = 1;
            }
            return result;
        }
        if ((!metal && !software && strcmp(mode, "ca")) || seconds < 1 || seconds > 600 || width < 64 || height < 64 || width > 7680 || height > 4320 || layers > 512) {
            fprintf(stderr, "invalid arguments\n");
            return 2;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSScreen *screen = NSScreen.mainScreen;
        if (!screen) { fprintf(stderr, "no GUI display\n"); return 2; }
        const double refreshHz = screen.maximumFramesPerSecond;
        const NSRect visible = screen.frame;
        const CGFloat w = MIN((CGFloat)width, visible.size.width), h = MIN((CGFloat)height, visible.size.height);
        // --backdrop: a static opaque window over the whole screen below the test window, so that the
        // other windows of the session (which may be animating on their own) are not composed.
        NSWindow *backdropWindow = nil;
        if (backdrop) {
            backdropWindow = [[NSWindow alloc] initWithContentRect:visible styleMask:NSWindowStyleMaskBorderless
                                                           backing:NSBackingStoreBuffered defer:NO];
            backdropWindow.level = NSFloatingWindowLevel;
            backdropWindow.hasShadow = NO;
            backdropWindow.opaque = YES;
            backdropWindow.ignoresMouseEvents = YES;
            backdropWindow.backgroundColor = [NSColor colorWithCalibratedRed:0.18 green:0.2 blue:0.24 alpha:1];
            [backdropWindow orderFrontRegardless];
        }
        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMaxX(visible) - w, NSMaxY(visible) - h, w, h)
                                                       styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.level = NSFloatingWindowLevel;
        window.hasShadow = NO;
        window.opaque = !blur;
        window.ignoresMouseEvents = YES;
        if (blur) window.backgroundColor = NSColor.clearColor;
        NSView *content = window.contentView;
        content.wantsLayer = YES;
        if (blur) {
            NSVisualEffectView *effect = [[NSVisualEffectView alloc] initWithFrame:content.bounds];
            effect.material = NSVisualEffectMaterialHUDWindow;
            effect.blendingMode = NSVisualEffectBlendingModeBehindWindow;
            effect.state = NSVisualEffectStateActive;
            effect.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
            [content addSubview:effect];
        } else {
            content.layer.backgroundColor = NSColor.blackColor.CGColor;
        }

        CVDisplayLinkRef link = NULL;
        if (CVDisplayLinkCreateWithActiveCGDisplays(&link) == kCVReturnSuccess && link) {
            CVDisplayLinkSetOutputCallback(link, linkCallback, NULL);
            CVDisplayLinkStart(link);
        }

        printf("rn_anim_pacing: mode %s, %.0fx%.0f window, %u layers%s, %.1f s, display %.2f Hz\n", mode, w, h, layers,
               blur ? ", behind-window blur" : "", seconds, refreshHz);
        int status = 0;
        double low = 0;
        if (software) {
            enum { kSurfaces = 3 };
            const size_t pixelsWide = (size_t)(w * window.backingScaleFactor), pixelsHigh = (size_t)(h * window.backingScaleFactor);
            NSMutableArray *surfaces = [NSMutableArray array];
            for (unsigned i = 0; i < kSurfaces; i++) {
                id surface = CFBridgingRelease(IOSurfaceCreate((__bridge CFDictionaryRef)@{
                    (__bridge NSString *)kIOSurfaceWidth: @(pixelsWide), (__bridge NSString *)kIOSurfaceHeight: @(pixelsHigh),
                    (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241)
                }));
                if (!surface) { fprintf(stderr, "no IOSurface\n"); return 3; }
                [surfaces addObject:surface];
            }
            CALayer *host = [CALayer layer];
            host.frame = content.bounds;
            host.contentsGravity = kCAGravityResize;
            host.opaque = YES;
            [content.layer addSublayer:host];
            [window orderFrontRegardless];
            __block unsigned frame = 0;
            __block uint64_t drawNs = 0, lastTick = atomic_load(&gLinkCallbacks);
            void (^present)(void) = ^{
                const uint64_t tick = atomic_load(&gLinkCallbacks);
                if (tick == lastTick) return;            // one frame per display refresh
                lastTick = tick;
                IOSurfaceRef surface = (__bridge IOSurfaceRef)surfaces[frame % kSurfaces];
                const uint64_t start = nowNs();
                drawSoftwareFrame(surface, frame);
                drawNs += nowNs() - start;
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                host.contents = (__bridge id)surface;
                [CATransaction commit];
                [CATransaction flush];
                frame++;
            };
            dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
            dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, 1000000ull, 200000ull);     // poll the display link tick at 1 kHz
            dispatch_source_set_event_handler(timer, present);
            dispatch_resume(timer);
            pump(1.0);
            const KernelSample before = sampleKernelFresh();
            const unsigned frameBefore = frame;
            const uint64_t drawBefore = drawNs;
            pump(seconds);
            const KernelSample after = sampleKernelFresh();
            const unsigned produced = frame - frameBefore;
            dispatch_source_cancel(timer);
            const double elapsed = (double)(after.hostNs - before.hostNs) / 1e9;
            printf("surface: %u CPU-drawn %zux%zu frames in %.2f s (%.2f fps), %.2f ms of drawing per frame\n", produced, pixelsWide, pixelsHigh,
                   elapsed, elapsed > 0 ? produced / elapsed : 0, produced ? (double)(drawNs - drawBefore) / 1e6 / produced : 0);
            low = reportKernel(before, after, refreshHz);
        } else if (!metal) {
            CALayer *host = [CALayer layer];
            host.frame = content.bounds;
            [content.layer addSublayer:host];
            [CATransaction begin];
            addServerAnimations(host, layers, NSMakeSize(w, h));
            [CATransaction commit];
            [window orderFrontRegardless];
            pump(1.0);                                  // window creation and first-frame work are not animation pacing
            const KernelSample before = sampleKernelFresh();
            const uint64_t linkBefore = atomic_load(&gLinkCallbacks);
            pump(seconds);
            const KernelSample after = sampleKernelFresh();
            const uint64_t linkAfter = atomic_load(&gLinkCallbacks);
            printf("display link: %.2f callbacks/s\n", (double)(linkAfter - linkBefore) / ((double)(after.hostNs - before.hostNs) / 1e9));
            low = reportKernel(before, after, refreshHz);
        } else {
            id<MTLDevice> device = deviceFromBundle(bundlePath);
            id<MTLCommandQueue> queue = [device newCommandQueue];
            if (!device || !queue) { fprintf(stderr, "no Metal device or command queue (is this process admitted? RN_METAL_COMPUTE=1)\n"); return 3; }
            printf("metal device: %s (%s)\n", device.name.UTF8String, class_getName(object_getClass(device)));
            CAMetalLayer *layer = [CAMetalLayer layer];
            layer.device = device;
            layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer.framebufferOnly = YES;
            layer.frame = content.bounds;
            layer.drawableSize = CGSizeMake(w * window.backingScaleFactor, h * window.backingScaleFactor);
            layer.displaySyncEnabled = YES;
            layer.allowsNextDrawableTimeout = YES;
            [content.layer addSublayer:layer];
            [window orderFrontRegardless];
            pump(0.5);

            const size_t capacity = (size_t)(seconds * 400) + 1024;
            double *presented = calloc(capacity, sizeof(double)), *frameMs = calloc(capacity, sizeof(double));
            __block _Atomic size_t presentedCount = 0;
            __block size_t frames = 0, failed = 0, nilDrawables = 0;
            __block BOOL running = YES;
            __block KernelSample before = {0}, after = {0};
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            const uint64_t warmupNs = 1000000000ull;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
                const uint64_t start = nowNs();
                BOOL measuring = NO;
                uint64_t last = 0;
                while (running) @autoreleasepool {
                    const uint64_t t = nowNs();
                    if (!measuring && t - start >= warmupNs) { measuring = YES; before = sampleKernelFresh(); last = 0; }
                    if (measuring && (double)(t - start - warmupNs) / 1e9 >= seconds) break;
                    id<CAMetalDrawable> drawable = [layer nextDrawable];
                    if (!drawable) { nilDrawables++; continue; }
                    id<MTLCommandBuffer> command = [queue commandBuffer];
                    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    const double phase = (double)(t % 2000000000ull) / 2e9;
                    pass.colorAttachments[0].texture = drawable.texture;
                    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.5 + 0.5 * sin(2 * M_PI * phase), 0.25, 0.5 + 0.5 * cos(2 * M_PI * phase), 1);
                    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
                    [encoder endEncoding];
                    if (measuring) {
                        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                            const size_t slot = atomic_fetch_add(&presentedCount, 1);
                            if (slot < capacity) presented[slot] = shown.presentedTime;
                        }];
                    }
                    [command presentDrawable:drawable];
                    [command commit];
                    [command waitUntilScheduled];
                    if (command.status == MTLCommandBufferStatusError) failed++;
                    const uint64_t end = nowNs();
                    if (measuring) {
                        if (last && frames < capacity) frameMs[frames++] = (double)(end - last) / 1e6;
                        last = end;
                    }
                }
                after = sampleKernelFresh();
                dispatch_semaphore_signal(done);
            });
            while (dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) pump(0.05);
            running = NO;
            pump(0.5);                                  // late presented handlers

            const double elapsed = (double)(after.hostNs - before.hostNs) / 1e9;
            printf("metal: %zu frames in %.2f s (%.2f fps), %zu failed command buffers, %zu nil drawables\n", frames, elapsed,
                   elapsed > 0 ? (double)frames / elapsed : 0, failed, nilDrawables);
            if (frames > 2) {
                qsort(frameMs, frames, sizeof(double), compareDouble);
                const double p99 = percentile(frameMs, frames, 99);
                printf("metal: frame interval p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms, 1%% low %.1f fps\n",
                       percentile(frameMs, frames, 50), percentile(frameMs, frames, 95), p99, frameMs[frames - 1], p99 > 0 ? 1000.0 / p99 : 0);
                low = p99 > 0 ? 1000.0 / p99 : 0;
            }
            size_t shown = atomic_load(&presentedCount);
            if (shown > capacity) shown = capacity;
            size_t valid = 0;
            for (size_t i = 0; i < shown; i++) if (presented[i] > 0) presented[valid++] = presented[i];
            if (valid > 2) {
                qsort(presented, valid, sizeof(double), compareDouble);
                size_t intervals = 0;
                for (size_t i = 1; i < valid; i++) {
                    const double delta = (presented[i] - presented[i - 1]) * 1000.0;
                    if (delta > 0) frameMs[intervals++] = delta;
                }
                qsort(frameMs, intervals, sizeof(double), compareDouble);
                const double p99 = percentile(frameMs, intervals, 99);
                printf("metal: presented-time interval p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms (%zu intervals), 1%% low %.1f fps\n",
                       percentile(frameMs, intervals, 50), percentile(frameMs, intervals, 95), p99, intervals ? frameMs[intervals - 1] : 0,
                       intervals, p99 > 0 ? 1000.0 / p99 : 0);
            } else {
                printf("metal: WindowServer reported %zu presented times\n", valid);
            }
            const double kernelLow = reportKernel(before, after, refreshHz);
            if (kernelLow > 0 && (low == 0 || kernelLow < low)) low = kernelLow;
            if (failed) status = 1;
            free(presented);
            free(frameMs);
        }
        if (link) { CVDisplayLinkStop(link); CVDisplayLinkRelease(link); }
        [window orderOut:nil];
        [backdropWindow orderOut:nil];
        const char *minimum = getenv("RN_ANIM_MIN_FPS_1PCT");
        if (minimum && low < atof(minimum)) {
            printf("FAIL: 1%% low %.1f fps is below the required %s fps\n", low, minimum);
            status = 1;
        }
        return status;
    }
}
