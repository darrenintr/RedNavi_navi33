// SPDX-License-Identifier: BSD-3-Clause
// Independent client of VideoToolbox. No linkage to the RedNavi runtime,
// capture APIs, recorder, or hooks. Only --direct explicitly registers a
// provider. RN_VT_FIRST_ONLY is one client object used in two link variants.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <unistd.h>

#ifdef RN_VT_FIRST_ONLY
#include <mach-o/dyld.h>
#else
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
typedef OSStatus (*Factory)(FourCharCode, CFAllocatorRef, void **);
typedef OSStatus (*RegisterEncoders)(void);
extern OSStatus VTRegisterVideoEncoderBundleDirectory(CFURLRef);
#endif
typedef struct {
    CMVideoCodecType type;
    CFStringRef identifier;
    const char *argument;
    const char *name;
} Codec;
#if defined(RN_VT_GVA_FIRST)
static const Codec h264 = {kCMVideoCodecType_H264, CFSTR("com.apple.videotoolbox.videoencoder.h264.gva"), "h264", "H.264"};
static const Codec hevc = {kCMVideoCodecType_HEVC, CFSTR("com.apple.videotoolbox.videoencoder.hevc.gva"), "hevc", "HEVC"};
#else
static const Codec h264 = {kCMVideoCodecType_H264, CFSTR("org.rednavi.vcn.h264"), "h264", "H.264"};
static const Codec hevc = {kCMVideoCodecType_HEVC, CFSTR("org.rednavi.vcn.hevc"), "hevc", "HEVC"};
#endif
static const Codec *const codecs[] = {&h264, &hevc};

typedef struct {
    NSMutableArray *samples;
    const Codec *codec;
} EncodeOutput;

enum { width = 1920, height = 1080, frames = 9 };
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) do { OSStatus rc_ = (x); if (rc_) { fprintf(stderr, "FAIL line %d: %s returned %d\n", __LINE__, #x, rc_); exit(1); } } while (0)

static CMTime timestamp(int i) { return CMTimeMake(3000 + 2 * i + (i >= 4 ? 11 : 0), 120); }
static CMTime duration(int i) { return CMTimeSubtract(timestamp(i + 1), timestamp(i)); }

#ifndef RN_VT_FIRST_ONLY
// This opt-out affects only the test process. A caller requiring RedNavi
// must see failure. A caller accepting other encoders must still get one.
static void checkFallback(void) {
    CHECK(!setenv("RN_VIDEO_DISABLE", "1", 1));
    VTCompressionSessionRef cm = NULL;
    for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++) {
        const Codec *codec = codecs[i];
        NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_EncoderID:
                                   (__bridge NSString *)codec->identifier};
        OSStatus rc = VTCompressionSessionCreate(NULL, width, height, codec->type,
                                                 (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &cm);
        CHECK(rc != noErr && !cm);
        printf("PASS disabled RedNavi %s rejected explicit encoder ID\n", codec->name);
    }
    OK(VTCompressionSessionCreate(NULL, width, height, h264.type, NULL, NULL, NULL, NULL, NULL, &cm));
    CFTypeRef name = NULL;
    OK(VTSessionCopyProperty(cm, kVTCompressionPropertyKey_EncoderID, NULL, &name));
    CHECK(name && !CFEqual(name, h264.identifier));
    printf("PASS disabled RedNavi, default selection fell back to %s\n", [(__bridge NSString *)name UTF8String]);
    CFRelease(name);
    VTCompressionSessionInvalidate(cm);
    CFRelease(cm);
}

#endif
static void encoded(void *context, void *source, OSStatus rc, VTEncodeInfoFlags flags, CMSampleBufferRef sb) {
    EncodeOutput *output = context;
    NSMutableArray *samples = output->samples;
    OK(rc);
    CHECK(sb && !(flags & kVTEncodeInfo_FrameDropped) && CMSampleBufferDataIsReady(sb));
    CHECK(CMSampleBufferGetNumSamples(sb) == 1 && CMSampleBufferGetTotalSampleSize(sb) > 0);
    @synchronized (samples) {
        int i = (int)samples.count;
        CHECK(i < frames && (intptr_t)source == i + 1);
        CHECK(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sb), timestamp(i)) == 0);
        CHECK(CMTimeCompare(CMSampleBufferGetDuration(sb), duration(i)) == 0);
        CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sb);
        CHECK(format && CMFormatDescriptionGetMediaSubType(format) == output->codec->type);
        NSArray *a = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sb, true);
        BOOL sync = ![a[0][(__bridge NSString *)kCMSampleAttachmentKey_NotSync] boolValue];
#if defined(RN_VT_GVA_FIRST)
        // GVA can restart the periodic interval at the forced IDR.
        if (!i || i == 3) CHECK(sync);
#else
        CHECK(sync == (i == 0 || i == 3 || i == 5));
#endif
        [samples addObject:(__bridge id)sb];
    }
}

static void decoded(void *context, void *source, OSStatus rc, VTDecodeInfoFlags flags, CVImageBufferRef image,
                    CMTime pts, CMTime dur) {
    (void)dur;
    OK(rc);
    int i = (int)(intptr_t)source - 1;
    CHECK(i >= 0 && i < frames && image && !(flags & kVTDecodeInfo_FrameDropped));
    CHECK(!CMTimeCompare(pts, timestamp(i)));
    CHECK(CVPixelBufferGetWidth(image) == width && CVPixelBufferGetHeight(image) == height);
    OK(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    CHECK(CVPixelBufferGetPlaneCount(image) == 2);
    const uint8_t *row = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0) +
                         540 * CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    CHECK(abs(row[64 + i * 160] - 200) < 13 && abs(row[1800] - 50) < 13);
    if (i) CHECK(abs(row[64 + (i - 1) * 160] - 50) < 13);
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    unsigned old = __atomic_fetch_or((unsigned *)context, 1u << i, __ATOMIC_RELAXED);
    CHECK(!(old & (1u << i)));
}

static NSDictionary *requireHardware(void) {
    return @{(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
}

#ifndef RN_VT_FIRST_ONLY
static NSNumber *deviceID(void) {
    io_service_t gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviAccel2"));
    if (!gpu) return nil;
    uint64_t rid = 0;
    kern_return_t kr = IORegistryEntryGetRegistryEntryID(gpu, &rid);
    IOObjectRelease(gpu);
    return kr == KERN_SUCCESS && rid ? @(rid) : nil;
}

static NSDictionary *requireGPU(NSNumber *rid) {
    return @{(__bridge NSString *)kVTVideoEncoderSpecification_RequiredEncoderGPURegistryID: rid,
             (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
}

// Enumeration and session creation are separate steps. The encoder service
// may reject a hardware request even if the client advertised a candidate.
static void reportSelection(const Codec *codec, NSString *label, NSDictionary *spec) {
    VTCompressionSessionRef cm = NULL;
    OSStatus rc = VTCompressionSessionCreate(NULL, width, height, codec->type,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &cm);
    printf("%s %s create %d", codec->name, label.UTF8String, rc);
    if (cm) {
        for (NSString *key in @[(__bridge NSString *)kVTCompressionPropertyKey_EncoderID,
                                (__bridge NSString *)kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                (__bridge NSString *)kVTCompressionPropertyKey_UsingGPURegistryID]) {
            CFTypeRef v = NULL;
            OSStatus property = VTSessionCopyProperty(cm, (__bridge CFStringRef)key, NULL, &v);
            id value = CFBridgingRelease(v);
            printf(" %s=%s (%d)", key.UTF8String, value ? [value description].UTF8String : "unknown", property);
        }
        VTCompressionSessionInvalidate(cm);
        CFRelease(cm);
    }
    puts("");
}

static void checkMissingGPU(const Codec *codec) {
    VTCompressionSessionRef cm = NULL;
    NSDictionary *spec = requireGPU(@(UINT64_MAX - 1));
    OSStatus rc = VTCompressionSessionCreate(NULL, width, height, codec->type,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &cm);
    CHECK(rc == kVTCouldNotFindVideoEncoderErr && !cm);
    printf("PASS %s nonexistent GPU rejected\n", codec->name);
}

#endif
static void roundTrip(const Codec *codec, NSString *label, NSDictionary *spec, BOOL bgra) {
    EncodeOutput output = {[NSMutableArray array], codec};
    NSMutableArray *samples = output.samples;
    VTCompressionSessionRef cm = NULL;
    OSType pixel = bgra ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *input = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(pixel)};
    OK(VTCompressionSessionCreate(NULL, width, height, codec->type,
                                  (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)input, NULL,
                                  encoded, &output, &cm));
    CFTypeRef name = NULL, hw = NULL;
    OSStatus n = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_EncoderID, NULL, &name);
    OSStatus h = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hw);
    printf("%s session %s, encoder %s (status %d), hardware %s (status %d)\n",
           codec->name, label.UTF8String, name ? [(__bridge NSString *)name UTF8String] : "unknown",
           n, hw == kCFBooleanTrue ? "yes" : "unconfirmed", h);
    CHECK(!n && name && CFEqual(name, codec->identifier) && !h && hw == kCFBooleanTrue);
    NSNumber *required = spec[(__bridge NSString *)kVTVideoEncoderSpecification_RequiredEncoderGPURegistryID];
    if (required) {
        CFTypeRef gpu = NULL;
        OSStatus status = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_UsingGPURegistryID, NULL, &gpu);
        NSNumber *selected = CFBridgingRelease(gpu);
        if (selected) CHECK(!status && [selected isEqual:required]);
        printf("Required GPU 0x%llx, VT session GPU %s (status %d)\n", required.unsignedLongLongValue,
               selected ? selected.stringValue.UTF8String : "unreported", status);
    }
    CFRelease(name);
    CFRelease(hw);
#if defined(RN_VT_GVA_FIRST)
    if (codec->type == kCMVideoCodecType_H264)
        OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_Main_AutoLevel));
#endif
    OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue));
    OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse));
    OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@5));
    OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@12000000));
    OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@60));
    CFTypeRef bitrate = NULL;
    OK(VTSessionCopyProperty(cm, kVTCompressionPropertyKey_AverageBitRate, NULL, &bitrate));
    CHECK(bitrate && [(__bridge NSNumber *)bitrate intValue] == 12000000);
    CFRelease(bitrate);
    OK(VTCompressionSessionPrepareToEncodeFrames(cm));
    for (int i = 0; i < frames; i++) @autoreleasepool {
        CVPixelBufferRef pb = NULL;
        OK(CVPixelBufferCreate(NULL, width, height, pixel, NULL, &pb));
        OK(CVPixelBufferLockBaseAddress(pb, 0));
        if (bgra) {
            uint8_t *base = CVPixelBufferGetBaseAddress(pb);
            size_t pitch = CVPixelBufferGetBytesPerRow(pb);
            const uint32_t dark = 0xff282828, light = 0xffd6d6d6;
            memset_pattern4(base, &dark, pitch * height);
            for (int row = 0; row < height; row++)
                memset_pattern4(base + row * pitch + i * 160 * 4, &light, 128 * 4);
        } else {
            uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
            memset(y, 50, pitch * height);
            for (int row = 0; row < height; row++) memset(y + row * pitch + i * 160, 200, 128);
            memset(CVPixelBufferGetBaseAddressOfPlane(pb, 1), 128, CVPixelBufferGetBytesPerRowOfPlane(pb, 1) * height / 2);
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
        NSDictionary *opts = @{(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES};
        OK(VTCompressionSessionEncodeFrame(cm, pb, timestamp(i), duration(i),
                                            i == 3 ? (__bridge CFDictionaryRef)opts : NULL, (void *)(intptr_t)(i + 1), NULL));
        CVPixelBufferRelease(pb);
    }
    OK(VTCompressionSessionCompleteFrames(cm, kCMTimeInvalid));
    VTCompressionSessionInvalidate(cm);
    CFRelease(cm);
    CHECK(samples.count == frames);

    unsigned seen = 0;
    VTDecompressionOutputCallbackRecord cb = {decoded, &seen};
    VTDecompressionSessionRef dec = NULL;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)samples[0]);
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:
                                 @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    NSDictionary *decodeSpec = @{
        (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO,
    };
    OK(VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)decodeSpec,
                                    (__bridge CFDictionaryRef)attrs, &cb, &dec));
    for (int i = 0; i < frames; i++)
        OK(VTDecompressionSessionDecodeFrame(dec, (__bridge CMSampleBufferRef)samples[i], 0, (void *)(intptr_t)(i + 1), NULL));
    OK(VTDecompressionSessionFinishDelayedFrames(dec));
    OK(VTDecompressionSessionWaitForAsynchronousFrames(dec));
    VTDecompressionSessionInvalidate(dec);
    CFRelease(dec);
    CHECK(__atomic_load_n(&seen, __ATOMIC_RELAXED) == (1u << frames) - 1);
    printf("PASS %s to %s %dx%d, %d encoded and decoded, PTS gap and keyframes checked\n",
           bgra ? "BGRA" : "NV12", codec->name, width, height, frames);
}

#ifdef RN_VT_FIRST_ONLY
// Only observe mapped images. Do not open the driver or ask for a list.
static BOOL mapped(const char *suffix) {
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char *file = _dyld_get_image_name(i);
        if (file && strstr(file, suffix)) return YES;
    }
    return NO;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        const Codec *codec = NULL;
        for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++)
            if (!strcmp(argv[1], codecs[i]->argument)) codec = codecs[i];
        if (!codec) return 2;
        alarm(30);
        setbuf(stdout, NULL);
        BOOL provider = mapped("/Contents/MacOS/RedNaviVCNEncoder");
        BOOL driver = mapped("/Contents/MacOS/RedNaviMTLDriver");
        printf("Before first session: native provider %d, Metal driver %d\n", provider, driver);
        CHECK(!driver);
#if defined(RN_VT_GVA_FIRST)
        CHECK(!provider);
        if (!strcmp(argv[2], "low-latency")) {
            NSMutableDictionary *spec = [requireHardware() mutableCopy];
            spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
            roundTrip(codec, @"first low latency request", spec, NO);
            return 0;
        }
#endif
        if (!strcmp(argv[2], "nv12") || !strcmp(argv[2], "bgra")) {
            roundTrip(codec, @"first hardware request", requireHardware(), !strcmp(argv[2], "bgra"));
            return 0;
        }
        BOOL software = !strcmp(argv[2], "software");
        if (!software && strcmp(argv[2], "disabled")) return 2;
        if (!software) CHECK(!provider);
        NSDictionary *spec = software ? @{
            (__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @NO
        } : nil;
        VTCompressionSessionRef session = NULL;
        OK(VTCompressionSessionCreate(NULL, width, height, codec->type, (__bridge CFDictionaryRef)spec,
                                      NULL, NULL, NULL, NULL, &session));
        CFTypeRef value = NULL;
        OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, NULL, &value));
        NSString *name = CFBridgingRelease(value);
        CHECK(name.length && ![name hasPrefix:@"org.rednavi."]);
        if (!software) CHECK(!mapped("/Contents/MacOS/RedNaviVCNEncoder"));
        printf("PASS %s %s selected %s\n", codec->name, argv[2], name.UTF8String);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        return 0;
    }
}
#else
static void registerDirect(const char *path) {
    NSBundle *bundle = [NSBundle bundleWithURL:[NSURL fileURLWithPath:@(path) isDirectory:YES]];
    CHECK(bundle && [bundle load]);
    NSArray *implementations = bundle.infoDictionary[@"CMClassImplementations"];
    void *lib = dlopen(bundle.executablePath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
    CHECK(lib);
    for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++) {
        const Codec *codec = codecs[i];
        NSString *factory = nil;
        for (NSDictionary *implementation in implementations) {
            if ([implementation[@"CMClassImplementationID"] isEqual:(__bridge NSString *)codec->identifier]) {
                CHECK(!factory);
                factory = implementation[@"CMFactoryFunction"];
            }
        }
        CHECK(factory.length > 0);
        Factory create = (Factory)dlsym(lib, factory.UTF8String);
        CHECK(create);
        void *instance = (void *)1;
        CHECK(create(kCMVideoCodecType_AV1, NULL, &instance) && !instance);
    }
    RegisterEncoders registerEncoders = (RegisterEncoders)dlsym(lib, "RedNaviVTRegisterEncoders");
    CHECK(registerEncoders);
    OK(registerEncoders());
    OK(registerEncoders());
    puts("DIRECT registration in this test process only");
}

static NSArray *copyEncoders(void) {
    CFArrayRef list = NULL;
    OK(VTCopyVideoEncoderList(NULL, &list));
    return CFBridgingRelease(list);
}

static unsigned nativeCount(const Codec *codec, NSArray *encoders, BOOL logAvailable) {
    unsigned visible = 0;
    for (NSDictionary *row in encoders) {
        if ([row[(__bridge NSString *)kVTVideoEncoderList_CodecType] unsignedIntValue] != codec->type) continue;
        NSString *name = row[(__bridge NSString *)kVTVideoEncoderList_EncoderID];
        BOOL hw = [row[(__bridge NSString *)kVTVideoEncoderList_IsHardwareAccelerated] boolValue];
        if (logAvailable)
            printf("%s available %s, hardware %s\n", codec->name, name.UTF8String ?: "(missing)", hw ? "yes" : "no");
        if (hw && [name isEqual:(__bridge NSString *)codec->identifier]) visible++;
    }
    return visible;
}

static BOOL reportSnapshot(const char *label, NSArray *encoders) {
    unsigned avc = nativeCount(&h264, encoders, NO), h265 = nativeCount(&hevc, encoders, NO);
    printf("%s native encoders: H.264 %u, HEVC %u\n", label, avc, h265);
    return avc != 0 && h265 != 0;
}

static BOOL checkDiscovery(const Codec *codec, NSArray *encoders, NSNumber *rid, BOOL direct) {
    unsigned visible = nativeCount(codec, encoders, YES);
    if (!visible) {
        reportSelection(codec, @"default", nil);
        if (rid) reportSelection(codec, @"required GPU", requireGPU(rid));
        printf("UNAVAILABLE RedNavi %s encoder\n", codec->name);
        return NO;
    }
    CHECK(visible == 1 && rid);
    roundTrip(codec, @"default", nil, NO);
    roundTrip(codec, @"required GPU", requireGPU(rid), NO);
    roundTrip(codec, @"explicit", @{
        (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: (__bridge NSString *)codec->identifier,
        (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
    }, NO);
    roundTrip(codec, @"default", nil, YES);
    if (direct) checkMissingGPU(codec);
    return YES;
}

static int usage(void) {
    fprintf(stderr, "usage: rn_vt_encoder_test --direct BUNDLE | --directory DIR | --system | --metal-first\n"
                    "       rn_vt_encoder_test --hardware-first h264|hevc | --list-first h264|hevc\n");
    return 2;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        alarm(60);
        setbuf(stdout, NULL);
        BOOL hardwareFirst = argc == 3 && !strcmp(argv[1], "--hardware-first");
        BOOL listFirst = argc == 3 && !strcmp(argv[1], "--list-first");
        if (hardwareFirst || listFirst) {
            for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++) {
                const Codec *codec = codecs[i];
                if (strcmp(argv[2], codec->argument)) continue;
                // Only list-first makes a VideoToolbox call before the session create.
                if (listFirst) reportSnapshot("First list", copyEncoders());
                roundTrip(codec, listFirst ? @"hardware after one list" : @"hardware first", requireHardware(), NO);
                return 0;
            }
            return usage();
        }
        BOOL direct = argc == 3 && !strcmp(argv[1], "--direct");
        BOOL metalFirst = argc == 2 && !strcmp(argv[1], "--metal-first");
        BOOL system = argc == 2 && !strcmp(argv[1], "--system");
        if (direct) {
            registerDirect(argv[2]);
        } else if (argc == 3 && !strcmp(argv[1], "--directory")) {
            NSURL *dir = [NSURL fileURLWithPath:@(argv[2]) isDirectory:YES];
            OK(VTRegisterVideoEncoderBundleDirectory((__bridge CFURLRef)dir));
            puts("DIRECTORY discovery without factory registration");
        } else if (system) {
            puts("SYSTEM discovery without registration or driver loading by this test");
        } else if (metalFirst) {
            printf("METAL FIRST enumerated %lu devices before VideoToolbox\n",
                   (unsigned long)MTLCopyAllDevices().count);
        } else {
            return usage();
        }
        NSArray *encoders = copyEncoders();
        if ((system || metalFirst) && !reportSnapshot("First list", encoders)) {
            puts("First list lacked at least one RedNavi encoder. Querying one fresh list.");
            encoders = copyEncoders();
            reportSnapshot("Second list", encoders);
        }
        NSNumber *rid = deviceID();
        if (rid) printf("RedNaviAccel2 registry ID 0x%llx\n", rid.unsignedLongLongValue);
        BOOL allVisible = YES;
        for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++) {
            if (!checkDiscovery(codecs[i], encoders, rid, direct)) allVisible = NO;
        }
        if (direct) checkFallback();
        return allVisible ? 0 : 3;
    }
}
#endif
