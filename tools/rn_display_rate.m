// What macOS believes the refresh of the display is, next to what the framebuffer tells it.
//
// A browser paces requestAnimationFrame on the display link, and the display link follows what the window server
// believes the period of the vertical blank is. That belief has one source in the kernel: the shared memory of
// the IOFramebuffer (StdFBShmem_t: vblCount, vblTime, vblDelta), which IOFramebuffer::handleVBL updates each time
// the driver calls the vertical blank procedure the family registered. This prints both ends:
//
//   - the shared memory of every framebuffer, sampled twice: how fast vblCount advances and what vblDelta holds;
//   - the mode CoreGraphics reports, NSScreen's maximumFramesPerSecond, the nominal period of a CVDisplayLink
//     and how often its callback really runs.
//   - RedNavi's measured scanout timing and the refresh rates exposed to CoreGraphics.
//
// Measured on the RX 7600 on 2026-11-21 (RedNaviFB 0.0.4): vblCount 0 and vblDelta 0 while the driver's own
// timer ran at 60 Hz, and a display link of 33.333 ms (30 Hz).
//
//     make build/Release/rn_display_rate
//     build/Release/rn_display_rate [seconds]
//     build/Release/rn_display_rate --settings
//
// RN_MIN_DISPLAY_HZ=<n> makes it fail when the display link runs slower than n callbacks a second;
// RN_REQUIRE_FB_VBL=1 makes it fail when vblCount of no framebuffer advanced.
#define IOFB_ARBITRARY_SIZE_CURSOR
#define IOFB_ARBITRARY_FRAMES_CURSOR 1
#import <Cocoa/Cocoa.h>
#import <CoreVideo/CoreVideo.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/graphics/IOGraphicsLib.h>
#import <IOKit/graphics/IOFramebufferShared.h>
#import <mach/mach_time.h>
#import <stdatomic.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

enum { kMaxFramebuffers = 8 };

static uint64_t absolute(volatile AbsoluteTime *t) { return ((uint64_t)t->hi << 32) | t->lo; }

static void printScanout(io_service_t fb) {
    if (!IOObjectConformsTo(fb, "AMDRedNaviFB")) return;
    io_registry_entry_t probe = IO_OBJECT_NULL;
    if (IORegistryEntryGetParentEntry(fb, kIOServicePlane, &probe) != KERN_SUCCESS) return;
    NSDictionary *display = CFBridgingRelease(IORegistryEntryCreateCFProperty(probe, CFSTR("navi33-display"), kCFAllocatorDefault, 0));
    if (!display)
        display = CFBridgingRelease(IORegistryEntryCreateCFProperty(probe, CFSTR("navi33-dcn-state"), kCFAllocatorDefault, 0));
    IOObjectRelease(probe);
    if (!display) return;

    NSString *transport = display[@"transport"] ?: @"Unknown";
    printf("RedNavi active transport: %s", transport.UTF8String);
    if (display[@"dig"]) printf(" (DIG %u, HPD selector %u)", [display[@"dig"] unsignedIntValue], [display[@"hpd_select"] unsignedIntValue]);
    printf("\n");
    const double period = [display[@"frame_period_ns"] doubleValue];
    if (period > 0) {
        printf("RedNavi scanout: %.3f Hz, %.4f ms per frame, %.3f MHz pixel clock, %u x %u total\n",
               1e9 / period, period / 1e6, [display[@"pixel_clock_khz"] doubleValue] / 1e3,
               [display[@"h_total"] unsignedIntValue], [display[@"v_total"] unsignedIntValue]);
    }
    if ([display[@"timing_valid"] boolValue]) {
        printf("  Active: %u x %u, %u bytes/row\n", [display[@"width"] unsignedIntValue],
               [display[@"height"] unsignedIntValue], [display[@"pitch_bytes"] unsignedIntValue]);
        printf("  Horizontal front porch/sync/back porch: %u/%u/%u pixels\n",
               [display[@"h_front_porch"] unsignedIntValue], [display[@"h_sync_width"] unsignedIntValue],
               [display[@"h_back_porch"] unsignedIntValue]);
        printf("  Vertical front porch/sync/back porch: %u/%u/%u lines\n",
               [display[@"v_front_porch"] unsignedIntValue], [display[@"v_sync_width"] unsignedIntValue],
               [display[@"v_back_porch"] unsignedIntValue]);
    }
    if (display[@"mode_count"])
        printf("RedNavi framebuffer modes: %u (modeset reason %u)\n", [display[@"mode_count"] unsignedIntValue],
               [display[@"modeset_reason"] unsignedIntValue]);
}

static void printRefreshOptions(CGDirectDisplayID display, CGDisplayModeRef current) {
    if (!current) return;
    NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(display, NULL));
    NSMutableOrderedSet<NSNumber *> *rates = [NSMutableOrderedSet orderedSet];
    for (id item in modes) {
        CGDisplayModeRef mode = (__bridge CGDisplayModeRef)item;
        if (CGDisplayModeGetWidth(mode) != CGDisplayModeGetWidth(current) ||
            CGDisplayModeGetHeight(mode) != CGDisplayModeGetHeight(current) ||
            CGDisplayModeGetPixelWidth(mode) != CGDisplayModeGetPixelWidth(current) ||
            CGDisplayModeGetPixelHeight(mode) != CGDisplayModeGetPixelHeight(current) ||
            !CGDisplayModeIsUsableForDesktopGUI(mode)) continue;
        const double hz = CGDisplayModeGetRefreshRate(mode);
        if (hz > 0) [rates addObject:@(hz)];
    }
    printf("CoreGraphics refresh rates at this resolution:");
    if (rates.count == 0) printf(" unavailable");
    for (NSNumber *rate in [rates.array sortedArrayUsingSelector:@selector(compare:)])
        printf(" %.3f Hz", rate.doubleValue);
    printf("\n");
}

static atomic_uint gCallbacks;
static CVReturn linkCallback(CVDisplayLinkRef link, const CVTimeStamp *now, const CVTimeStamp *out,
                             CVOptionFlags in, CVOptionFlags *flagsOut, void *context) {
    atomic_fetch_add(&gCallbacks, 1);
    return kCVReturnSuccess;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && strcmp(argv[1], "--settings") == 0) {
            NSString *pane = @"x-apple.systempreferences:com.apple.preference.displays";
            if (@available(macOS 13.0, *)) pane = @"x-apple.systempreferences:com.apple.Displays-Settings.extension";
            if ([NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:pane]]) return 0;
            fprintf(stderr, "Could not open Displays settings.\n");
            return 1;
        }
        const double seconds = argc > 1 ? atof(argv[1]) : 3.0;
        if (argc > 2 || seconds <= 0) { fprintf(stderr, "Usage: rn_display_rate [positive seconds | --settings]\n"); return 2; }
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        const double nsPerTick = (double)tb.numer / tb.denom;

        // The shared memory of each framebuffer, mapped read-only.
        StdFBShmem_t *shmem[kMaxFramebuffers] = {0};
        char names[kMaxFramebuffers][128];
        unsigned fbCount = 0;
        io_iterator_t it = IO_OBJECT_NULL;
        IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it);
        for (io_service_t fb; fbCount < kMaxFramebuffers && (fb = IOIteratorNext(it)); IOObjectRelease(fb)) {
            io_name_t name;
            IORegistryEntryGetName(fb, name);
            printScanout(fb);
            io_connect_t connect = IO_OBJECT_NULL;
            kern_return_t kr = IOServiceOpen(fb, mach_task_self(), kIOFBSharedConnectType, &connect);
            mach_vm_address_t address = 0;
            mach_vm_size_t size = 0;
            if (kr == KERN_SUCCESS)
                kr = IOConnectMapMemory64(connect, kIOFBCursorMemory, mach_task_self(), &address, &size, kIOMapAnywhere | kIOMapReadOnly);
            if (kr != KERN_SUCCESS || size < sizeof(StdFBShmem_t)) {
                printf("%s: the shared memory could not be mapped (0x%x)\n", name, kr);
                continue;
            }
            strlcpy(names[fbCount], name, sizeof(names[fbCount]));
            shmem[fbCount++] = (StdFBShmem_t *)address;
        }
        if (it) IOObjectRelease(it);

        const CGDirectDisplayID display = CGMainDisplayID();
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(display);
        CVDisplayLinkRef link = NULL;
        CVDisplayLinkCreateWithCGDisplay(display, &link);
        const CVTime nominal = link ? CVDisplayLinkGetNominalOutputVideoRefreshPeriod(link) : kCVZeroTime;
        if (link) CVDisplayLinkSetOutputCallback(link, linkCallback, NULL);

        uint64_t count0[kMaxFramebuffers];
        for (unsigned i = 0; i < fbCount; i++) count0[i] = shmem[i]->vblCount;
        const uint64_t start = mach_absolute_time();
        if (link) CVDisplayLinkStart(link);
        [NSThread sleepForTimeInterval:seconds];
        const unsigned callbacks = atomic_load(&gCallbacks);
        const uint64_t end = mach_absolute_time();
        if (link) CVDisplayLinkStop(link);
        const double elapsed = (double)(end - start) * nsPerTick / 1e9;

        bool fbAdvanced = false;
        for (unsigned i = 0; i < fbCount; i++) {
            const uint64_t advanced = shmem[i]->vblCount - count0[i];
            if (advanced) fbAdvanced = true;
            const uint64_t last = absolute(&shmem[i]->vblTime);
            const uint64_t now = mach_absolute_time();
            printf("%s: vblCount advanced %llu in %.3f s (%.2f Hz), vblDelta %.4f ms, vblDeltaReal %.4f ms",
                   names[i], advanced, elapsed, advanced / elapsed,
                   (double)absolute(&shmem[i]->vblDelta) * nsPerTick / 1e6,
                   (double)absolute(&shmem[i]->vblDeltaReal) * nsPerTick / 1e6);
            if (last && last <= now) printf(", last vblTime %.1f ms ago", (double)(now - last) * nsPerTick / 1e6);
            printf("\n");
        }
        if (!fbCount) printf("no framebuffer with shared memory\n");

        NSScreen *screen = NSScreen.mainScreen;
        printf("CoreGraphics mode: %zux%zu, refresh %.2f Hz (0 means the mode list hides it)\n",
               mode ? CGDisplayModeGetWidth(mode) : 0, mode ? CGDisplayModeGetHeight(mode) : 0,
               mode ? CGDisplayModeGetRefreshRate(mode) : 0.0);
        printRefreshOptions(display, mode);
        printf("NSScreen: maximumFramesPerSecond %ld\n", screen ? (long)screen.maximumFramesPerSecond : 0L);
        const double linkHz = callbacks / elapsed;
        if (link && nominal.timeValue)
            printf("display link: nominal period %.4f ms (%.2f Hz), %u callbacks in %.3f s (%.2f Hz)\n",
                   1e3 * nominal.timeValue / nominal.timeScale, (double)nominal.timeScale / nominal.timeValue,
                   callbacks, elapsed, linkHz);
        else
            printf("display link: %u callbacks in %.3f s (%.2f Hz), no nominal period\n", callbacks, elapsed, linkHz);
        if (mode) CGDisplayModeRelease(mode);
        if (link) CVDisplayLinkRelease(link);

        const char *minHz = getenv("RN_MIN_DISPLAY_HZ");
        if (minHz && linkHz < atof(minHz)) { printf("The display link ran below the required %s Hz.\n", minHz); return 1; }
        const char *requireFb = getenv("RN_REQUIRE_FB_VBL");
        if (requireFb && !strcmp(requireFb, "1") && !fbAdvanced) { printf("No framebuffer counted a vertical blank.\n"); return 1; }
        return 0;
    }
}
