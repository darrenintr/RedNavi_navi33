// SPDX-License-Identifier: BSD-3-Clause
// Independent client of VideoToolbox. No linkage to the RedNavi runtime,
// capture APIs, recorder, or hooks. Only --direct registers an encoder.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <unistd.h>

typedef OSStatus (*Factory)(FourCharCode, CFAllocatorRef, void **);
typedef OSStatus (*RegisterEncoders)(void);
extern OSStatus VTRegisterVideoEncoderBundleDirectory(CFURLRef);
static NSString *const identifier = @"org.rednavi.vcn.h264";
enum { width = 1920, height = 1080, frames = 9 };
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) do { OSStatus rc_ = (x); if (rc_) { fprintf(stderr, "FAIL line %d: %s returned %d\n", __LINE__, #x, rc_); exit(1); } } while (0)

static CMTime timestamp(int i) { return CMTimeMake(3000 + 2 * i + (i >= 4 ? 11 : 0), 120); }
static CMTime duration(int i) { return CMTimeSubtract(timestamp(i + 1), timestamp(i)); }

// This opt-out affects only the test process. A caller requiring RedNavi
// must see failure. A caller accepting other encoders must still get one.
static void checkFallback(void) {
    CHECK(!setenv("RN_VIDEO_DISABLE", "1", 1));
    NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: identifier};
    VTCompressionSessionRef cm = NULL;
    OSStatus rc = VTCompressionSessionCreate(NULL, width, height, kCMVideoCodecType_H264,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &cm);
    CHECK(rc != noErr && !cm);
    OK(VTCompressionSessionCreate(NULL, width, height, kCMVideoCodecType_H264, NULL, NULL, NULL, NULL, NULL, &cm));
    CFTypeRef name = NULL;
    OK(VTSessionCopyProperty(cm, kVTCompressionPropertyKey_EncoderID, NULL, &name));
    CHECK(name && !CFEqual(name, (__bridge CFStringRef)identifier));
    printf("PASS disabled RedNavi, default selection fell back to %s\n", [(__bridge NSString *)name UTF8String]);
    CFRelease(name);
    VTCompressionSessionInvalidate(cm);
    CFRelease(cm);
}

static void encoded(void *context, void *source, OSStatus rc, VTEncodeInfoFlags flags, CMSampleBufferRef sb) {
    NSMutableArray *samples = (__bridge NSMutableArray *)context;
    OK(rc);
    CHECK(sb && !(flags & kVTEncodeInfo_FrameDropped) && CMSampleBufferDataIsReady(sb));
    @synchronized (samples) {
        int i = (int)samples.count;
        CHECK((intptr_t)source == i + 1);
        CHECK(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sb), timestamp(i)) == 0);
        CHECK(CMTimeCompare(CMSampleBufferGetDuration(sb), duration(i)) == 0);
        CHECK(CMFormatDescriptionGetMediaSubType(CMSampleBufferGetFormatDescription(sb)) == kCMVideoCodecType_H264);
        NSArray *a = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sb, true);
        BOOL sync = ![a[0][(__bridge NSString *)kCMSampleAttachmentKey_NotSync] boolValue];
        CHECK(sync == (i == 0 || i == 3 || i == 5));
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
static void reportSelection(NSString *label, NSDictionary *spec) {
    VTCompressionSessionRef cm = NULL;
    OSStatus rc = VTCompressionSessionCreate(NULL, width, height, kCMVideoCodecType_H264,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &cm);
    printf("AVC %s create %d", label.UTF8String, rc);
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

static void checkMissingGPU(void) {
    VTCompressionSessionRef cm = NULL;
    NSDictionary *spec = requireGPU(@(UINT64_MAX - 1));
    OSStatus rc = VTCompressionSessionCreate(NULL, width, height, kCMVideoCodecType_H264,
                                             (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &cm);
    CHECK(rc == kVTCouldNotFindVideoEncoderErr && !cm);
    puts("PASS nonexistent GPU rejected");
}

static void roundTrip(NSString *label, NSDictionary *spec, BOOL bgra) {
    NSMutableArray *samples = [NSMutableArray array];
    VTCompressionSessionRef cm = NULL;
    OSType pixel = bgra ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *input = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(pixel)};
    OK(VTCompressionSessionCreate(NULL, width, height, kCMVideoCodecType_H264,
                                  (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)input, NULL,
                                  encoded, (__bridge void *)samples, &cm));
    CFTypeRef name = NULL, hw = NULL;
    OSStatus n = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_EncoderID, NULL, &name);
    OSStatus h = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hw);
    printf("AVC session %s, encoder %s (status %d), hardware %s (status %d)\n",
           label.UTF8String, name ? [(__bridge NSString *)name UTF8String] : "unknown",
           n, hw == kCFBooleanTrue ? "yes" : "unconfirmed", h);
    CHECK(!n && name && CFEqual(name, (__bridge CFStringRef)identifier) && !h && hw == kCFBooleanTrue);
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
    OK(VTDecompressionSessionCreate(NULL, format, NULL, (__bridge CFDictionaryRef)attrs, &cb, &dec));
    for (int i = 0; i < frames; i++)
        OK(VTDecompressionSessionDecodeFrame(dec, (__bridge CMSampleBufferRef)samples[i], 0, (void *)(intptr_t)(i + 1), NULL));
    OK(VTDecompressionSessionWaitForAsynchronousFrames(dec));
    VTDecompressionSessionInvalidate(dec);
    CFRelease(dec);
    CHECK(__atomic_load_n(&seen, __ATOMIC_RELAXED) == (1u << frames) - 1);
    printf("PASS %s to H.264 %dx%d, %d encoded and decoded, PTS gap and keyframes checked\n",
           bgra ? "BGRA" : "NV12", width, height, frames);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        alarm(20);
        setbuf(stdout, NULL);
        if (argc == 3 && !strcmp(argv[1], "--direct")) {
            NSBundle *bundle = [NSBundle bundleWithURL:[NSURL fileURLWithPath:@(argv[2]) isDirectory:YES]];
            CHECK(bundle && [bundle load]);
            NSDictionary *impl = [bundle.infoDictionary[@"CMClassImplementations"] firstObject];
            CHECK([impl[@"CMClassImplementationID"] isEqual:identifier]);
            void *lib = dlopen(bundle.executablePath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
            CHECK(lib);
            Factory create = (Factory)dlsym(lib, [impl[@"CMFactoryFunction"] UTF8String]);
            CHECK(create);
            void *instance = (void *)1;
            CHECK(create(kCMVideoCodecType_HEVC, NULL, &instance) && !instance);
            RegisterEncoders registerEncoders = (RegisterEncoders)dlsym(lib, "RedNaviVTRegisterEncoders");
            CHECK(registerEncoders);
            OK(registerEncoders());
            OK(registerEncoders());
            puts("DIRECT registration in this test process only");
        } else if (argc == 3 && !strcmp(argv[1], "--directory")) {
            NSURL *dir = [NSURL fileURLWithPath:@(argv[2]) isDirectory:YES];
            OK(VTRegisterVideoEncoderBundleDirectory((__bridge CFURLRef)dir));
            puts("DIRECTORY discovery without factory registration");
        } else if (argc == 2 && !strcmp(argv[1], "--system")) {
            puts("SYSTEM discovery without registration or driver loading by this test");
        } else {
            fprintf(stderr, "usage: rn_vt_encoder_test --direct BUNDLE | --directory DIR | --system\n");
            return 2;
        }
        CFArrayRef encoders = NULL;
        OK(VTCopyVideoEncoderList(NULL, &encoders));
        unsigned visible = 0;
        for (NSDictionary *row in CFBridgingRelease(encoders)) {
            if ([row[(__bridge NSString *)kVTVideoEncoderList_CodecType] unsignedIntValue] != kCMVideoCodecType_H264) continue;
            NSString *name = row[(__bridge NSString *)kVTVideoEncoderList_EncoderID];
            BOOL hw = [row[(__bridge NSString *)kVTVideoEncoderList_IsHardwareAccelerated] boolValue];
            printf("AVC available %s, hardware %s\n", name.UTF8String, hw ? "yes" : "no");
            if (hw && [name isEqual:identifier]) visible++;
        }
        NSNumber *rid = deviceID();
        if (rid) printf("RedNaviAccel2 registry ID 0x%llx\n", rid.unsignedLongLongValue);
        if (!visible) {
            reportSelection(@"default", nil);
            if (rid) reportSelection(@"required GPU", requireGPU(rid));
            puts("UNAVAILABLE RedNavi H.264 encoder");
            return 3;
        }
        CHECK(visible == 1 && rid);
        roundTrip(@"default", nil, NO);
        roundTrip(@"required GPU", requireGPU(rid), NO);
        roundTrip(@"explicit", @{(__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: identifier,
                                 (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES}, NO);
        roundTrip(@"default", nil, YES);
        if (!strcmp(argv[1], "--direct")) {
            checkMissingGPU();
            checkFallback();
        }
        return 0;
    }
}
