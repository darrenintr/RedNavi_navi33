// SPDX-License-Identifier: BSD-3-Clause
// Main-display SDR capture via ScreenCaptureKit and the installed RADV ICD.
// Never changes the desktop plug-in, starts an audio stream or captures stills.
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <IOKit/IOKitLib.h>
#import "rn_record_writer.h"
#include <poll.h>
#include <signal.h>
#include <unistd.h>

static volatile sig_atomic_t interrupted;
static void stop(int sig) { (void)sig; interrupted = 1; }

// Sample published counters twice, outside the per-frame capture path.
// A display refresh, an updated scanout and an encoded frame are distinct.
typedef struct {
    BOOL valid;
    uint64_t vblanks, native, cpu, stalls, slow, slower;
} DisplaySample;

static DisplaySample displaySample(void) {
    io_service_t p = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!p) return (DisplaySample){0};
    NSDictionary *targets = CFBridgingRelease(IORegistryEntryCreateCFProperty(p, CFSTR("navi33-render-targets"), NULL, 0));
    NSDictionary *pacing = CFBridgingRelease(IORegistryEntryCreateCFProperty(p, CFSTR("navi33-present-pacing"), NULL, 0));
    NSDictionary *queue = CFBridgingRelease(IORegistryEntryCreateCFProperty(p, CFSTR("navi33-queue-stall"), NULL, 0));
    NSDictionary *scan = CFBridgingRelease(IORegistryEntryCreateCFProperty(p, CFSTR("navi33-scan-takeover"), NULL, 0));
    IOObjectRelease(p);
    if (!targets[@"native_latched"] || !pacing[@"vblanks"] || !pacing[@"cpu_flips"] || !queue[@"stalls"] ||
        !scan[@"anim_16_7_25ms"] || !scan[@"anim_gt_25ms"])
        return (DisplaySample){0};
    return (DisplaySample){YES, [pacing[@"vblanks"] unsignedLongLongValue],
                            [targets[@"native_latched"] unsignedLongLongValue],
                            [pacing[@"cpu_flips"] unsignedLongLongValue], [queue[@"stalls"] unsignedLongLongValue],
                            [scan[@"anim_16_7_25ms"] unsignedLongLongValue], [scan[@"anim_gt_25ms"] unsignedLongLongValue]};
}

static BOOL printDisplayRates(DisplaySample a, DisplaySample b, double elapsed) {
    if (!a.valid || !b.valid || b.vblanks <= a.vblanks || b.native < a.native ||
        b.cpu < a.cpu || b.stalls < a.stalls || b.slow < a.slow || b.slower < a.slower || elapsed <= 0) {
        puts("RedNavi display counters unavailable or stale.");
        return NO;
    }
    printf("System-wide estimates: native_latched %.1f/s, vblanks %.1f/s, cpu_flips %llu, queue stalls %llu\n",
           (b.native - a.native) / elapsed, (b.vblanks - a.vblanks) / elapsed,
           b.cpu - a.cpu, b.stalls - a.stalls);
    // SubmitStats excludes idle periods over 50 ms and counts requests that
    // may still be superseded. These are neither input latency nor game FPS.
    printf("Display submit intervals over %.2f s: 16.7-25 ms %llu, 25-50 ms %llu\n",
           elapsed, b.slow - a.slow, b.slower - a.slower);
    return YES;
}

static SCDisplay *mainDisplay(void) {
    if (!CGPreflightScreenCaptureAccess() && !CGRequestScreenCaptureAccess()) {
        fprintf(stderr, "Allow Screen Recording for this terminal in System Settings, then retry.\n");
        return nil;
    }
    __block SCDisplay *display;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:YES onScreenWindowsOnly:YES
        completionHandler:^(SCShareableContent *content, NSError *error) {
            if (error) fprintf(stderr, "ScreenCaptureKit: %s\n", error.localizedDescription.UTF8String);
            for (SCDisplay *d in content.displays) if (d.displayID == CGMainDisplayID()) display = d;
            dispatch_semaphore_signal(done);
        }];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) return nil;
    return display;
}

static BOOL setCapture(SCStream *stream, BOOL running) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL ok;
    void (^completion)(NSError *) = ^(NSError *err) {
        ok = err == nil;
        if (err) fprintf(stderr, "ScreenCaptureKit: %s\n", err.localizedDescription.UTF8String);
        dispatch_semaphore_signal(done);
    };
    if (running) [stream startCaptureWithCompletionHandler:completion];
    else [stream stopCaptureWithCompletionHandler:completion];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
        fprintf(stderr, "ScreenCaptureKit timed out\n");
        return NO;
    }
    return ok;
}

static BOOL record(NSURL *destination, int seconds, int fps, BOOL cursor) {
    SCDisplay *display = mainDisplay();
    if (!display) {
        fprintf(stderr, "No main display available for capture.\n");
        return NO;
    }
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display.displayID);
    if (!mode) {
        fprintf(stderr, "Cannot read main display mode.\n");
        return NO;
    }
    size_t width = CGDisplayModeGetPixelWidth(mode), height = CGDisplayModeGetPixelHeight(mode);
    CGDisplayModeRelease(mode);
    RNRecorder *recorder = [RNRecorder new];
    if (![recorder.movie open:destination width:(uint32_t)width height:(uint32_t)height fps:fps]) return NO;

    // A full display can reuse the composited picture. A list of windows to
    // hide can force an independent composition for each screen update.
    SCContentFilter *filter = [[SCContentFilter alloc] initWithDisplay:display excludingWindows:@[]];
    SCStreamConfiguration *cfg = [SCStreamConfiguration new];
    cfg.width = width;
    cfg.height = height;
    cfg.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    cfg.colorMatrix = kCVImageBufferYCbCrMatrix_ITU_R_709_2;
    cfg.colorSpaceName = kCGColorSpaceITUR_709;
    cfg.minimumFrameInterval = CMTimeMake(1, fps);
    cfg.queueDepth = 4;
    // With a cursor-free remote stream already active, adding a cursor to
    // this stream can force a second composition on every display update.
    cfg.showsCursor = cursor;
    cfg.capturesAudio = NO;
    SCStream *stream = [[SCStream alloc] initWithFilter:filter configuration:cfg delegate:recorder];
    dispatch_queue_t queue = dispatch_queue_create("org.rednavi.record.capture", DISPATCH_QUEUE_SERIAL);
    NSError *error = nil;
    if (![stream addStreamOutput:recorder type:SCStreamOutputTypeScreen sampleHandlerQueue:queue error:&error]) {
        fprintf(stderr, "ScreenCaptureKit: %s\n", error.localizedDescription.UTF8String);
        return NO;
    }
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    signal(SIGHUP, stop);
    if (!setCapture(stream, YES)) return NO;
    printf("Main display, cursor %s, no audio. %s\n", cursor ? "included" : "hidden",
           destination ? destination.path.fileSystemRepresentation : "Benchmark only. No file.");
    if (!seconds) puts("Press Return or Ctrl-C to finish.");
    fflush(stdout);
    DisplaySample before = destination ? (DisplaySample){0} : displaySample();
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t cpu = clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
    struct pollfd input = { .fd = !seconds && isatty(STDIN_FILENO) ? STDIN_FILENO : -1, .events = POLLIN };
    while (!interrupted && !recorder.encoderFailed && !recorder.sourceError) {
        if (seconds && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start >= seconds * NSEC_PER_SEC) break;
        if (poll(&input, 1, 50) > 0) break;
    }
    CMTime end = CMClockGetTime(stream.synchronizationClock ?: CMClockGetHostTimeClock());
    double elapsed = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9;
    DisplaySample after = destination ? (DisplaySample){0} : displaySample();
    BOOL stopped = !recorder.sourceError && setCapture(stream, NO);
    [stream removeStreamOutput:recorder type:SCStreamOutputTypeScreen error:NULL];
    __block BOOL ok;
    dispatch_sync(queue, ^{ ok = [recorder finishAt:end]; });
    double cpuMs = (clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) - cpu) / 1e6;
    RNRecordWriter *m = recorder.movie;
    printf("%.2f s, VCN %lu/%lu frames (%.1f fps), skipped under load %lu, submit mean/peak %.3f/%.3f ms, process CPU %.1f ms\n",
           elapsed, (unsigned long)m.encoded, (unsigned long)m.submitted,
           elapsed > 0 ? m.encoded / elapsed : 0, (unsigned long)recorder.dropped,
           m.totalSubmitMs / MAX(1ul, m.submitted), m.peakSubmitMs, cpuMs);
    if (!destination && stopped && ok) printDisplayRates(before, after, elapsed);
    if (recorder.sourceError)
        fprintf(stderr, "ScreenCaptureKit: %s\n", recorder.sourceError.localizedDescription.UTF8String);
    if (destination && ok)
        printf("%s %s\n", stopped ? "Saved" : "Saved partial movie", destination.path.fileSystemRepresentation);
    return stopped && ok;
}

static int positive(const char *str, int max) {
    char *end;
    long n = strtol(str, &end, 10);
    return *str && !*end && n > 0 && n <= max ? (int)n : 0;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        int seconds = 0, fps = 60;
        BOOL benchmark = NO, cursor = NO, monitor = NO, fpsSpecified = NO;
        NSURL *destination = nil;
        for (int i = 1; i < argc; ++i) {
            if (!strcmp(argv[i], "--benchmark")) benchmark = YES;
            else if (!strcmp(argv[i], "--monitor")) monitor = YES;
            else if (!strcmp(argv[i], "--cursor")) cursor = YES;
            else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
                if (!(seconds = positive(argv[++i], INT_MAX))) goto usage;
            } else if (!strcmp(argv[i], "--fps") && i + 1 < argc) {
                fpsSpecified = YES;
                if (!(fps = positive(argv[++i], 120))) goto usage;
            } else if (!destination && argv[i][0] != '-' && [@(argv[i]).pathExtension.lowercaseString isEqualToString:@"mov"]) {
                destination = [NSURL fileURLWithPath:@(argv[i])];
            } else goto usage;
        }
        if (monitor) {
            if (!seconds || destination || benchmark || cursor || fpsSpecified) goto usage;
            puts("Reading RedNavi display counters only. No capture or encoding.");
            fflush(stdout);
            DisplaySample before = displaySample();
            uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            sleep(seconds);
            DisplaySample after = displaySample();
            return printDisplayRates(before, after, (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9) ? 0 : 1;
        }
        if (benchmark == (destination != nil) || (benchmark && !seconds)) goto usage;
        if (destination && [NSFileManager.defaultManager fileExistsAtPath:destination.path]) {
            fprintf(stderr, "Refusing to overwrite %s\n", destination.path.fileSystemRepresentation);
            return 2;
        }
        return record(destination, seconds, fps, cursor) ? 0 : 1;
    usage:
        fprintf(stderr, "usage: rn_record [--cursor] [--fps 1..120] [--seconds N] OUTPUT.mov\n"
                        "       rn_record [--cursor] [--fps 1..120] --seconds N --benchmark\n"
                        "       rn_record --seconds N --monitor\n");
        return 2;
    }
}
