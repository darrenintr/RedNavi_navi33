// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Live desktop animation pacing probe for the RedNavi display path.
//
// Three windowed workloads and one offscreen workload:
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
// The kernel counters are system-wide diagnostics. navi33-present-pacing samples the
// generation of the last flip *request* at IRQ drain time, not the identity or
// presentation time of the window's drawable.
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
// RN_ANIM_MIN_FPS_1PCT=<n> requires a 1% low strictly above n, using at least
// 100 intervals. Metal uses drawable presentation times; offscreen measures only
// render service time. CA and surface modes have no per-window presentation times.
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

#include "rn_frame_stats.h"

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
    BOOL cpuCopyValid;
    uint64_t cpuFlips, cpuWritten, cpuSkipped;
} KernelSample;

static uint64_t nowNs(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
static uint64_t threadCpuNs(void) { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

static uint64_t dictU64(NSDictionary *d, NSString *key) {
    id v = d[key];
    return [v respondsToSelector:@selector(unsignedLongLongValue)] ? [v unsignedLongLongValue] : 0;
}

static KernelSample sampleKernel(void) {
    KernelSample s = {0};
    s.hostNs = nowNs();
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
        s.cpuCopyValid = pacing[@"cpu_flips"] && pacing[@"cpu_written_bytes"] && pacing[@"cpu_skipped_bytes"];
        s.cpuFlips = dictU64(pacing, @"cpu_flips");
        s.cpuWritten = dictU64(pacing, @"cpu_written_bytes");
        s.cpuSkipped = dictU64(pacing, @"cpu_skipped_bytes");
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

static void reportKernel(KernelSample a, KernelSample b) {
    if (!a.valid || !b.valid) {
        printf("kernel: scanout statistics are not published (no RedNaviProbe)\n");
        return;
    }
    const double seconds = (double)(b.hostNs - a.hostNs) / 1e9;
    static const char *const names[5] = {"<=10.5 ms", "10.5-12 ms", "12-16.7 ms", "16.7-25 ms", "25-50 ms"};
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
    if (a.pacingValid && b.pacingValid) {
        const uint64_t vblanks = b.pacingVblanks - a.pacingVblanks, fresh = b.pacingNewFrames - a.pacingNewFrames;
        const uint64_t r1 = b.pacingRepeat1 - a.pacingRepeat1, r2 = b.pacingRepeat2 - a.pacingRepeat2, r3 = b.pacingRepeat3Plus - a.pacingRepeat3Plus;
        printf("kernel: %llu vblanks, %llu flip request generation changes, repeat buckets 1/2/3+: %llu/%llu/%llu, max counted repeat %llu\n",
               vblanks, fresh, r1, r2, r3, b.pacingMaxRepeat);
    }
    if (a.cpuCopyValid && b.cpuCopyValid && b.cpuFlips > a.cpuFlips &&
        b.cpuWritten >= a.cpuWritten && b.cpuSkipped >= a.cpuSkipped) {
        const uint64_t flips = b.cpuFlips - a.cpuFlips;
        const uint64_t written = b.cpuWritten - a.cpuWritten, skipped = b.cpuSkipped - a.cpuSkipped;
        printf("kernel: %llu CPU flip requests, %.2f MiB written/request, %.2f%% of visible bytes skipped\n",
               flips, (double)written / flips / 1048576.0,
               written + skipped ? 100.0 * skipped / (written + skipped) : 0.0);
    }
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
    *lowOut = rn_one_percent_low(frameMs, frames);
    printf("offscreen: %ux%u, %u layers, %u frames, %u failed, mean %.2f ms (%.1f fps), p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms, "
           "over 100/120 fps budget %u/%u\n", width, height, layers, frames, failed, total / frames, 1000.0 * frames / total,
           percentile(frameMs, frames, 50), percentile(frameMs, frames, 95), p99, frameMs[frames - 1], over100, over120);
    if (*lowOut > 0) printf("offscreen: render-time 1%% low %.2f fps (not display FPS)\n", *lowOut);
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
        const char *minimum = getenv("RN_ANIM_MIN_FPS_1PCT");
        double target = 0;
        if (minimum) {
            char *end;
            target = strtod(minimum, &end);
            if (*end || !isfinite(target) || target <= 0) {
                fprintf(stderr, "RN_ANIM_MIN_FPS_1PCT must be a finite positive FPS\n");
                return 2;
            }
        }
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
            char *end;
            const double hz = rate ? strtod(rate, &end) : 100.0;
            if ((rate && *end) || !isfinite(hz) || hz < 1 || hz > 1000) {
                fprintf(stderr, "RN_ANIM_REFRESH_HZ must be between 1 and 1000 Hz\n");
                return 2;
            }
            double low = 0;
            int result = runOffscreen(bundlePath, width, height, layers, frames, hz, paced, &low);
            if (minimum && !(low > target)) {
                printf("FAIL: offscreen render-time 1%% low does not exceed %s fps\n", minimum);
                result = 1;
            }
            return result;
        }
        if ((!metal && !software && strcmp(mode, "ca")) || !isfinite(seconds) || seconds < 1 || seconds > 600 || width < 64 || height < 64 || width > 7680 || height > 4320 || layers > 512) {
            fprintf(stderr, "invalid arguments\n");
            return 2;
        }
        if (minimum && !metal) {
            fprintf(stderr, "FAIL: %s has no per-window presentation timestamps; use --mode metal for a display FPS gate\n", mode);
            return 1;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSScreen *screen = NSScreen.mainScreen;
        if (!screen) { fprintf(stderr, "no GUI display\n"); return 2; }
        CGDirectDisplayID display = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        CGDisplayModeRef displayMode = CGDisplayCopyDisplayMode(display);
        const double refreshHz = displayMode ? CGDisplayModeGetRefreshRate(displayMode) : 0;
        if (displayMode) CGDisplayModeRelease(displayMode);
        if (minimum && refreshHz > 0 && refreshHz <= target) {
            fprintf(stderr, "FAIL: active display mode %.2f Hz cannot exceed %s fps\n", refreshHz, minimum);
            return 1;
        }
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
        if (CVDisplayLinkCreateWithCGDisplay(display, &link) == kCVReturnSuccess && link) {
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
            reportKernel(before, after);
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
            reportKernel(before, after);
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
            NSMutableData *stampStorage = [NSMutableData dataWithLength:capacity * sizeof(double)];
            double *frameMs = calloc(capacity, sizeof(double));
            if (!stampStorage || !frameMs) { free(frameMs); return 3; }
            dispatch_group_t callbacks = dispatch_group_create();
            __block size_t submitted = 0, intervals = 0, nilDrawables = 0;
            __block _Atomic size_t failed = 0;
            __block KernelSample before = {0}, after = {0};
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            const uint64_t warmupNs = 1000000000ull;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
                const uint64_t start = nowNs();
                BOOL measuring = NO;
                uint64_t last = 0;
                for (;;) @autoreleasepool {
                    uint64_t t = nowNs();
                    if (!measuring && t - start >= warmupNs) { measuring = YES; before = sampleKernelFresh(); t = nowNs(); }
                    if (measuring && (double)(t - before.hostNs) / 1e9 >= seconds) break;
                    id<CAMetalDrawable> drawable = [layer nextDrawable];
                    if (!drawable) { if (measuring) nilDrawables++; continue; }
                    id<MTLCommandBuffer> command = [queue commandBuffer];
                    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    const double phase = (double)(t % 2000000000ull) / 2e9;
                    pass.colorAttachments[0].texture = drawable.texture;
                    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.5 + 0.5 * sin(2 * M_PI * phase), 0.25, 0.5 + 0.5 * cos(2 * M_PI * phase), 1);
                    id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
                    if (!encoder) { atomic_fetch_add(&failed, 1); break; }
                    [encoder endEncoding];
                    if (measuring) {
                        const size_t slot = submitted++;
                        if (slot < capacity) {
                            dispatch_group_enter(callbacks);
                            [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                                // Retain the fixed-size storage even if the bounded drain times out.
                                @synchronized (stampStorage) {
                                    ((double *)stampStorage.mutableBytes)[slot] = shown.presentedTime;
                                }
                                dispatch_group_leave(callbacks);
                            }];
                        }
                        dispatch_group_enter(callbacks);
                        [command addCompletedHandler:^(id<MTLCommandBuffer> cb) {
                            if (cb.status != MTLCommandBufferStatusCompleted) atomic_fetch_add(&failed, 1);
                            dispatch_group_leave(callbacks);
                        }];
                    }
                    [command presentDrawable:drawable];
                    [command commit];
                    [command waitUntilScheduled];
                    const uint64_t end = nowNs();
                    if (measuring) {
                        if (last && intervals < capacity) frameMs[intervals++] = (double)(end - last) / 1e6;
                        last = end;
                    }
                }
                after = sampleKernelFresh();
                dispatch_semaphore_signal(done);
            });
            while (dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) pump(0.05);
            const uint64_t deadline = nowNs() + 1000000000ull;
            while (dispatch_group_wait(callbacks, DISPATCH_TIME_NOW) && nowNs() < deadline) pump(0.01);
            const BOOL complete = dispatch_group_wait(callbacks, DISPATCH_TIME_NOW) == 0;

            printf("metal: %zu measured submissions, %zu failures, %zu nil drawables\n", submitted, atomic_load(&failed), nilDrawables);
            if (intervals) {
                qsort(frameMs, intervals, sizeof(double), compareDouble);
                printf("metal: scheduled interval p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms\n",
                       percentile(frameMs, intervals, 50), percentile(frameMs, intervals, 95),
                       percentile(frameMs, intervals, 99), frameMs[intervals - 1]);
            }
            if (complete && submitted <= capacity && !atomic_load(&failed) && !nilDrawables) {
                double *times = stampStorage.mutableBytes;
                const size_t n = rn_presentation_intervals(times, submitted);
                if (n) printf("metal: presented interval p50 %.2f ms, p95 %.2f ms, p99 %.2f ms, max %.2f ms (%zu intervals)\n",
                              percentile(times, n, 50), percentile(times, n, 95), percentile(times, n, 99), times[n - 1], n);
                low = rn_one_percent_low(times, n);
            }
            if (low > 0) printf("metal: drawable presentation 1%% low %.2f fps (slowest 1%% mean interval)\n", low);
            else printf("metal: drawable presentation 1%% low unavailable (incomplete, invalid or fewer than 100 intervals)\n");
            reportKernel(before, after);
            if (atomic_load(&failed)) status = 1;
            free(frameMs);
        }
        if (link) { CVDisplayLinkStop(link); CVDisplayLinkRelease(link); }
        [window orderOut:nil];
        [backdropWindow orderOut:nil];
        if (minimum && !(low > target)) {
            printf("FAIL: drawable presentation 1%% low not established above %s fps\n", minimum);
            status = 1;
        }
        return status;
    }
}
