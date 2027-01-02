// SPDX-License-Identifier: BSD-3-Clause
// Independent VideoToolbox client. Only the separate RN_VT_COMPAT_TEST
// build uses the opt-in API. All clients share the bitstream and pixel checks.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <unistd.h>
#ifdef RN_VT_COMPAT_TEST
#include "rn_vt_compat.h"
#endif
#if defined(RN_VT_COMPAT_TEST) || defined(RN_VT_DRIVER_DELAY)
#include <dispatch/dispatch.h>
#include <time.h>
#endif
#if !defined(RN_VT_FIRST_ONLY) || defined(RN_VT_GVA_FIRST) || defined(RN_VT_DRIVER_DELAY)
#import <IOKit/IOKitLib.h>
#define RN_VT_CHECK_GVA_DEVICE 1
#endif

#ifdef RN_VT_FIRST_ONLY
#include <mach-o/dyld.h>
#else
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
#define GVA_H264_ID CFSTR("com.apple.videotoolbox.videoencoder.h264.gva")
#if defined(RN_VT_GVA_FIRST) || (defined(RN_VT_DRIVER_DELAY) && defined(RN_VT_FIRST_ONLY))
static const Codec h264 = {kCMVideoCodecType_H264, GVA_H264_ID, "h264", "H.264"};
#else
static const Codec h264 = {kCMVideoCodecType_H264, CFSTR("org.rednavi.vcn.h264"), "h264", "H.264"};
#endif
#if defined(RN_VT_GVA_FIRST)
static const Codec hevc = {kCMVideoCodecType_HEVC, CFSTR("com.apple.videotoolbox.videoencoder.hevc.gva"), "hevc", "HEVC"};
#else
static const Codec hevc = {kCMVideoCodecType_HEVC, CFSTR("org.rednavi.vcn.hevc"), "hevc", "HEVC"};
#endif
static const Codec *const codecs[] = {&h264, &hevc};

typedef struct {
    NSMutableArray *samples;
    const Codec *codec;
    BOOL appleRateControl;
    BOOL pictureQP;
    BOOL layers;
    BOOL timedKeys;
#if defined(RN_VT_COMPAT_TEST) || defined(RN_VT_DRIVER_DELAY)
    dispatch_semaphore_t available;
#endif
#ifdef RN_VT_DRIVER_DELAY
    uint64_t received;
#endif
} EncodeOutput;

enum { width = 1920, height = 1080, frames = 9 };
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) do { OSStatus rc_ = (x); if (rc_) { fprintf(stderr, "FAIL line %d: %s returned %d\n", __LINE__, #x, rc_); exit(1); } } while (0)

static CMTime timestamp(int i) { return CMTimeMake(3000 + 2 * i + (i >= 4 ? 11 : 0), 120); }
static CMTime duration(int i) { return CMTimeSubtract(timestamp(i + 1), timestamp(i)); }

#if defined(RN_VT_DRIVER_DELAY) && !defined(RN_VT_FIRST_ONLY)
#define RN_VT_STAGED_QP 1
#include "rn_vt_avc_picture.h"
#include "rn_vt_cbr_motion.h"
// An IDR at 3 starts a fresh pair. The ordinary five-picture GOP
// boundary at 5 is already a base picture.
static BOOL enhancement(int i) { return i == 1 || i == 4 || i == 6 || i == 8; }
#endif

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
#ifdef RN_VT_DRIVER_DELAY
    uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
#endif
    EncodeOutput *output = context;
    NSMutableArray *samples = output->samples;
    OK(rc);
    CHECK(sb && !(flags & kVTEncodeInfo_FrameDropped) && CMSampleBufferDataIsReady(sb));
    CHECK(CMSampleBufferGetNumSamples(sb) == 1 && CMSampleBufferGetTotalSampleSize(sb) > 0);
    @synchronized (samples) {
#ifdef RN_VT_DRIVER_DELAY
        output->received = now;
#endif
        int i = (int)samples.count;
        CHECK(i < frames && (intptr_t)source == i + 1);
        CHECK(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sb), timestamp(i)) == 0);
        CHECK(CMTimeCompare(CMSampleBufferGetDuration(sb), duration(i)) == 0);
        CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sb);
        CHECK(format && CMFormatDescriptionGetMediaSubType(format) == output->codec->type);
        NSArray *a = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sb, !output->pictureQP);
        if (output->pictureQP) CHECK(a.count == 1);
        BOOL sync = ![a[0][(__bridge NSString *)kCMSampleAttachmentKey_NotSync] boolValue];
        // AppleGVA restarts the five-frame interval at the forced IDR.
        // The native provider keeps the original periodic boundary.
        int periodic = CFEqual(output->codec->identifier, GVA_H264_ID) ? 8 : 5;
        BOOL periodicIDR = !output->appleRateControl && !output->pictureQP && i == periodic;
        // The PTS gap from picture 3 to 4 is 13/120 s. The time limit
        // triggers at 4 and the independent count limit still fires at 5.
        CHECK(sync == (i == 0 || i == 3 || periodicIDR || (output->timedKeys && i == 4)));
        if (output->timedKeys) {
            uint8_t nal = 0;
            OK(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(sb), 4, 1, &nal));
            int kind = output->codec->type == kCMVideoCodecType_H264 ? nal & 31 : (nal >> 1) & 63;
            BOOL idr = output->codec->type == kCMVideoCodecType_H264 ? kind == 5 : kind == 19 || kind == 20;
            CHECK(idr == sync);
        }
#ifdef RN_VT_STAGED_QP
        BOOL nonref = output->layers && enhancement(i);
        if (output->pictureQP) checkAVCPicture(sb, i, sync, nonref);
        if (output->layers) {
            uint8_t nal;
            OK(CMBlockBufferCopyDataBytes(CMSampleBufferGetDataBuffer(sb), 4, 1, &nal));
            CHECK(!!(nal & 0x60) == !nonref);
            NSNumber *depends = a[0][(__bridge NSString *)kCMSampleAttachmentKey_IsDependedOnByOthers];
            CHECK([depends isEqual:@NO] == nonref);
        }
#endif
        if (output->appleRateControl && !i && output->codec->type == kCMVideoCodecType_H264) {
            // Apple's low-latency request implies High profile and infinite GOP.
            // Check the emitted SPS instead of forcing Main on this session.
            const uint8_t *sps = NULL;
            size_t length = 0;
            OK(CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, &sps, &length, NULL, NULL));
            CHECK(sps && length >= 2 && (sps[0] & 31) == 7 && sps[1] == 100);
        }
        [samples addObject:(__bridge id)sb];
    }
#if defined(RN_VT_COMPAT_TEST) || defined(RN_VT_DRIVER_DELAY)
    if (output->available) dispatch_semaphore_signal(output->available);
#endif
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
// Only --hardware-first can expect GVA here. Verify the paired live
// accelerator after session creation, without a Metal or VT discovery call.
static BOOL hasGVAH264(void) {
    io_service_t gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviAccel2"));
    if (!gpu) return NO;
    id bundle = CFBridgingRelease(IORegistryEntryCreateCFProperty(gpu, CFSTR("IODVDBundleName"), NULL, 0));
    id caps = CFBridgingRelease(IORegistryEntryCreateCFProperty(gpu, CFSTR("IOGVAH264EncodeCapabilities"), NULL, 0));
    IOObjectRelease(gpu);
    return [bundle isEqual:@"RedNaviVADriver"] && [caps isKindOfClass:[NSDictionary class]];
}
#endif

#ifdef RN_VT_CHECK_GVA_DEVICE
static NSNumber *deviceID(void) {
    io_service_t gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviAccel2"));
    if (!gpu) return nil;
    uint64_t rid = 0;
    kern_return_t kr = IORegistryEntryGetRegistryEntryID(gpu, &rid);
    IOObjectRelease(gpu);
    return kr == KERN_SUCCESS && rid ? @(rid) : nil;
}
#endif

#ifndef RN_VT_FIRST_ONLY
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
#ifdef RN_VT_COMPAT_TEST
#include "rn_vt_compat_cases.h"
#endif
#ifdef RN_VT_DRIVER_DELAY
// Standard VT properties only. No RedNavi compatibility library, Metal
// enumeration or low-latency rate-controller replacement in this client.
static void requestImmediateOutput(VTCompressionSessionRef session, BOOL native) {
    CFStringRef key = kVTCompressionPropertyKey_MaxFrameDelayCount;
    if (native) {
        CFDictionaryRef supported = NULL;
        OK(VTSessionCopySupportedPropertyDictionary(session, &supported));
        CHECK(supported && CFDictionaryContainsKey(supported, key));
        CFRelease(supported);
        CFTypeRef initial = NULL;
        OK(VTSessionCopyProperty(session, key, NULL, &initial));
        CHECK(initial && CFEqual(initial, (__bridge CFNumberRef)@0));
        CFRelease(initial);
        for (NSNumber *bad in @[@(-2), @1.5, @YES, @(INT64_MAX)])
            CHECK(VTSessionSetProperty(session, key, (__bridge CFTypeRef)bad) != noErr);
        for (NSNumber *limit in @[@(kVTUnlimitedFrameDelayCount), @1, @0]) {
            OK(VTSessionSetProperty(session, key, (__bridge CFTypeRef)limit));
            CFTypeRef got = NULL;
            OK(VTSessionCopyProperty(session, key, NULL, &got));
            CHECK(got && CFEqual(got, (__bridge CFTypeRef)limit));
            CFRelease(got);
        }
    } else {
        OK(VTSessionSetProperty(session, key, (__bridge CFNumberRef)@0));
    }
}

// Exercise standard settings on a normal VT session. Independently test
// the additional Intel VT keys and reject stale accelerator identifiers.
static void checkTiming(VTCompressionSessionRef session) {
#define K(x) ((__bridge NSString *)kVTCompressionPropertyKey_##x)
    NSDictionary *settings = @{K(AllowOpenGOP): @NO, K(PrioritizeEncodingSpeedOverQuality): @YES,
                               K(SuggestedLookAheadFrameCount): @0, K(MaxKeyFrameInterval): @0,
                               K(MaxKeyFrameIntervalDuration): @0.1};
    CFDictionaryRef supported = NULL;
    OK(VTSessionCopySupportedPropertyDictionary(session, &supported));
    CHECK(supported);
    OK(VTSessionSetProperties(session, (__bridge CFDictionaryRef)settings));
    for (NSString *name in settings) {
        CFStringRef key = (__bridge CFStringRef)name;
        CHECK(CFDictionaryContainsKey(supported, key));
        CHECK(VTSessionSetProperty(session, key, CFSTR("invalid")) != noErr);
        CFTypeRef actual = NULL;
        OK(VTSessionCopyProperty(session, key, NULL, &actual));
        CHECK(actual && CFEqual(actual, (__bridge CFTypeRef)settings[name]));
        CFRelease(actual);
    }
    NSNumber *rid = deviceID();
    CHECK(rid);
    CHECK(CFDictionaryContainsKey(supported, CFSTR("MetalRegistryID")));
    CHECK(CFDictionaryContainsKey(supported, CFSTR("LowLatencyMode")));
    CFRelease(supported);
    OK(VTSessionSetProperty(session, CFSTR("MetalRegistryID"), (__bridge CFNumberRef)rid));
    NSNumber *badID = @(rid.unsignedLongLongValue ^ 1);
    CHECK(VTSessionSetProperty(session, CFSTR("MetalRegistryID"), (__bridge CFNumberRef)badID) != noErr);
    CFTypeRef actualID = NULL;
    OK(VTSessionCopyProperty(session, CFSTR("MetalRegistryID"), NULL, &actualID));
    CHECK(actualID && CFEqual(actualID, (__bridge CFNumberRef)rid));
    CFRelease(actualID);
    for (NSNumber *mode in @[@YES, @NO]) {
        OK(VTSessionSetProperty(session, CFSTR("LowLatencyMode"), (__bridge CFBooleanRef)mode));
        CFTypeRef actual = NULL;
        OK(VTSessionCopyProperty(session, CFSTR("LowLatencyMode"), NULL, &actual));
        CHECK(actual && CFEqual(actual, (__bridge CFBooleanRef)mode));
        CFRelease(actual);
    }
    for (NSNumber *bad in @[@YES, @(-1), @1.5, @(INT64_MAX), @(NAN)]) {
        CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval,
                                   (__bridge CFTypeRef)bad) != noErr);
    }
    CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_SuggestedLookAheadFrameCount,
                               (__bridge CFTypeRef)@1) != noErr);
    CHECK(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration,
                               (__bridge CFTypeRef)@(-1)) != noErr);
    CHECK(VTSessionSetProperty(session, CFSTR("UnknownPropertyForTest"), kCFBooleanTrue)
          == kVTPropertyNotSupportedErr);
#undef K
}
#endif
typedef enum { defaultRate, externalRate, constantRate, layerRate, externalLayers, timedRate } RateMode;

#ifdef RN_VT_STAGED_QP
static void checkQPSupport(VTCompressionSessionRef cm, BOOL expected) {
    CFStringRef key = kVTCompressionPropertyKey_SupportsBaseFrameQP;
    CFTypeRef value = NULL;
    OK(VTSessionCopyProperty(cm, key, NULL, &value));
    CHECK(value == (expected ? kCFBooleanTrue : kCFBooleanFalse));
    CFRelease(value);
}
#endif

static void runRoundTrip(const Codec *codec, NSString *label, NSDictionary *spec, BOOL bgra,
                         BOOL hardwareFirst, RateMode rateMode) {
    BOOL pictureQP = rateMode == externalRate || rateMode == externalLayers;
    EncodeOutput output = {.samples = [NSMutableArray array], .codec = codec, .pictureQP = pictureQP,
                           .layers = rateMode == layerRate || rateMode == externalLayers,
                           .timedKeys = rateMode == timedRate};
    NSMutableArray *samples = output.samples;
    VTCompressionSessionRef cm = NULL;
    OSType pixel = bgra ? kCVPixelFormatType_32BGRA : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSDictionary *input = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(pixel)};
#ifdef RN_VT_DRIVER_DELAY
    uint64_t requested = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), startup = 0;
#endif
#ifdef RN_VT_COMPAT_TEST
    BOOL low = [spec[VT_SPEC(EnableLowLatencyRateControl)] boolValue];
    if (low) output.available = dispatch_semaphore_create(0);
    uint64_t longest = 0;
    cm = createCompat(codec, spec, input, encoded, &output);
#else
    NSString *rateKey = (__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl;
    output.appleRateControl = [spec[rateKey] boolValue];
    OSStatus createStatus = VTCompressionSessionCreate(NULL, width, height, codec->type,
        (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)input, NULL, encoded, &output, &cm);
    if (createStatus) {
        fprintf(stderr, "%s %s VTCompressionSessionCreate returned %d\n", codec->name,
                label.UTF8String, (int)createStatus);
        exit(1);
    }
    CHECK(cm);
#endif
#ifndef RN_VT_FIRST_ONLY
    static const Codec gvaH264 = {kCMVideoCodecType_H264, GVA_H264_ID, "h264", "H.264"};
    if (hardwareFirst && codec == &h264 && hasGVAH264())
        codec = output.codec = &gvaH264;
#else
    (void)hardwareFirst;
#endif
    CFTypeRef name = NULL, hw = NULL;
    OSStatus n = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_EncoderID, NULL, &name);
    OSStatus h = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hw);
    printf("%s session %s, encoder %s (status %d), hardware %s (status %d)\n",
           codec->name, label.UTF8String, name ? [(__bridge NSString *)name UTF8String] : "unknown",
           n, hw == kCFBooleanTrue ? "yes" : "unconfirmed", h);
    NSNumber *required = spec[(__bridge NSString *)kVTVideoEncoderSpecification_RequiredEncoderGPURegistryID];
    CHECK(!n && name && !h && hw == kCFBooleanTrue);
    BOOL matched = CFEqual(name, codec->identifier);
#ifdef RN_VT_CHECK_GVA_DEVICE
    NSNumber *preferred = spec[(__bridge NSString *)kVTVideoEncoderSpecification_PreferredEncoderGPURegistryID];
    NSNumber *target = required ?: preferred;
    BOOL qualified = NO;
    // VT can qualify the automatic AppleGVA ID with the PCIe accelerator ID
    // even when UsingGPURegistryID is null. Query only after session creation.
    if (CFEqual(codec->identifier, GVA_H264_ID) && (target || !matched)) {
        NSNumber *rid = deviceID();
        CHECK(rid && (!target || [rid isEqual:target]));
        NSString *expected = [NSString stringWithFormat:@"%@.%llx", (__bridge NSString *)GVA_H264_ID,
                              rid.unsignedLongLongValue];
        qualified = [(__bridge NSString *)name isEqual:expected];
        matched = qualified;
    }
#endif
    CHECK(matched);
#if defined(RN_VT_DRIVER_DELAY) && defined(RN_VT_FIRST_ONLY)
    if (target) {
        CFTypeRef gpu = NULL;
        OK(VTSessionCopyProperty(cm, kVTCompressionPropertyKey_UsingGPURegistryID, NULL, &gpu));
        CHECK(gpu ? CFEqual(gpu, (__bridge CFNumberRef)target) : qualified);
        printf("%s GPU 0x%llx confirmed by %s\n", required ? "Required" : "Preferred",
               target.unsignedLongLongValue, gpu ? "VT" : "GPU-qualified GVA ID");
        if (gpu) CFRelease(gpu);
    }
#else
    if (required) {
        CFTypeRef gpu = NULL;
        OSStatus status = VTSessionCopyProperty(cm, kVTCompressionPropertyKey_UsingGPURegistryID, NULL, &gpu);
        NSNumber *selected = CFBridgingRelease(gpu);
        if (selected) CHECK(!status && [selected isEqual:required]);
        printf("Required GPU 0x%llx, VT session GPU %s (status %d)\n", required.unsignedLongLongValue,
               selected ? selected.stringValue.UTF8String : "unreported", status);
    }
#endif
    CFRelease(name);
    CFRelease(hw);
#if defined(RN_VT_GVA_FIRST) || defined(RN_VT_DRIVER_DELAY)
    if (!output.appleRateControl && CFEqual(codec->identifier, GVA_H264_ID))
        OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_Main_AutoLevel));
#endif
#ifdef RN_VT_COMPAT_TEST
    if (low) {
        checkBool(cm, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        checkBool(cm, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    } else
#endif
    {
        OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue));
        OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse));
    }
#ifdef RN_VT_DRIVER_DELAY
    BOOL remoteGVA = CFEqual(codec->identifier, GVA_H264_ID);
    uint64_t first = 0, following = 0, slowest = 0;
    if (remoteGVA) output.available = dispatch_semaphore_create(0);
    requestImmediateOutput(cm, !remoteGVA);
    if (output.timedKeys) checkTiming(cm);
#endif
    if (!output.appleRateControl && !pictureQP)
        OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@5));
    CFStringRef rate = rateMode == constantRate ? kVTCompressionPropertyKey_ConstantBitRate :
                                                kVTCompressionPropertyKey_AverageBitRate;
    if (rateMode == constantRate) {
        CFDictionaryRef supported = NULL;
        OK(VTSessionCopySupportedPropertyDictionary(cm, &supported));
        CHECK(supported && CFDictionaryContainsKey(supported, rate));
        CFRelease(supported);
        for (NSNumber *bad in @[@0, @(-2), @1.5, @YES, @(INT64_MAX)])
            CHECK(VTSessionSetProperty(cm, rate, (__bridge CFTypeRef)bad) != noErr);
    }
    OK(VTSessionSetProperty(cm, rate, (__bridge CFNumberRef)@12000000));
    OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@60));
    if (rateMode == layerRate) {
        CFStringRef fraction = kVTCompressionPropertyKey_BaseLayerFrameRateFraction;
        CHECK(VTSessionSetProperty(cm, fraction, (__bridge CFNumberRef)@0.25) != noErr);
        OK(VTSessionSetProperty(cm, fraction, (__bridge CFNumberRef)@0.5));
        CFTypeRef value = NULL;
        OK(VTSessionCopyProperty(cm, fraction, NULL, &value));
        CHECK(value && CFEqual(value, (__bridge CFNumberRef)@0.5));
        CFRelease(value);
    }
    if (rateMode == constantRate) {
        CHECK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@12000000) != noErr);
        if (codec->type == kCMVideoCodecType_H264 && bgra)
            OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel));
    }
    CFTypeRef bitrate = NULL;
    OK(VTSessionCopyProperty(cm, rate, NULL, &bitrate));
    CHECK(bitrate && [(__bridge NSNumber *)bitrate intValue] == 12000000);
    CFRelease(bitrate);
#ifdef RN_VT_STAGED_QP
    const BOOL checkQP = pictureQP || rateMode == layerRate || rateMode == constantRate;
    if (checkQP) {
        CFStringRef key = kVTCompressionPropertyKey_SupportsBaseFrameQP;
        CFDictionaryRef properties = NULL;
        OK(VTSessionCopySupportedPropertyDictionary(cm, &properties));
        NSDictionary *info = CFBridgingRelease(properties);
        NSDictionary *entry = info[(__bridge NSString *)key];
        CHECK([entry[(__bridge NSString *)kVTPropertyReadWriteStatusKey]
               isEqual:(__bridge NSString *)kVTPropertyReadWriteStatus_ReadOnly]);
        CHECK(VTSessionSetProperty(cm, key, kCFBooleanTrue) == kVTPropertyReadOnlyErr);
        checkQPSupport(cm, rateMode != constantRate);
    }
    if (pictureQP) {
        CFStringRef profile = kVTCompressionPropertyKey_ProfileLevel;
        CHECK(VTSessionSetProperty(cm, profile, kVTProfileLevel_H264_High_3_1) != noErr);
        OK(VTSessionSetProperty(cm, kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CABAC));
        CFStringRef requested = bgra ? kVTProfileLevel_H264_High_AutoLevel : kVTProfileLevel_H264_High_4_2;
        OK(VTSessionSetProperty(cm, profile, requested));
        CHECK(VTSessionSetProperty(cm, profile, kVTProfileLevel_H264_High_3_2) != noErr);
        CFTypeRef readback = NULL;
        OK(VTSessionCopyProperty(cm, profile, NULL, &readback));
        CHECK(readback && CFEqual(readback, requested));
        CFRelease(readback);
    }
#endif
    OK(VTCompressionSessionPrepareToEncodeFrames(cm));
    for (int i = 0; i < frames; i++) @autoreleasepool {
        if (rateMode == constantRate && i == 4) {
            OK(VTSessionSetProperty(cm, rate, (__bridge CFNumberRef)@6000000));
            CFTypeRef got = NULL;
            OK(VTSessionCopyProperty(cm, rate, NULL, &got));
            CHECK(got && CFEqual(got, (__bridge CFNumberRef)@6000000));
            CFRelease(got);
        }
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
        NSString *force = (__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame;
        NSDictionary *opts = i == 3 ? @{force: @YES} : nil;
#ifdef RN_VT_STAGED_QP
        if (pictureQP) {
            NSString *baseQP = (__bridge NSString *)kVTEncodeFrameOptionKey_BaseFrameQP;
            NSMutableDictionary *request = [@{force: i == 3 ? @YES : @NO, baseQP: @(expectedQP(i))} mutableCopy];
            if (output.layers && enhancement(i)) request[@"RequestNonReferenceFrame"] = @YES;
            opts = request;
        }
#endif
#if defined(RN_VT_COMPAT_TEST) || defined(RN_VT_DRIVER_DELAY)
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
#endif
        OK(VTCompressionSessionEncodeFrame(cm, pb, timestamp(i), duration(i),
                                            (__bridge CFDictionaryRef)opts, (void *)(intptr_t)(i + 1), NULL));
#ifdef RN_VT_DRIVER_DELAY
        // AppleGVA uses VTEncoderXPCService. Its IPC callback can arrive
        // after the API returns, but must not need another input or drain.
        if (remoteGVA)
            CHECK(!dispatch_semaphore_wait(output.available, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
        @synchronized (samples) {
            CHECK(samples.count == (NSUInteger)i + 1 && output.received >= start);
            uint64_t elapsed = output.received - start;
            if (!i) { first = elapsed; startup = output.received - requested; }
            else following += elapsed;
            if (elapsed > slowest) slowest = elapsed;
        }
#endif
#ifdef RN_VT_COMPAT_TEST
        // A delayed encoder cannot satisfy this by flushing at the end.
        if (low) {
            CHECK(!dispatch_semaphore_wait(output.available, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
            uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
            if (elapsed > longest) longest = elapsed;
        }
#endif
        CVPixelBufferRelease(pb);
    }
#ifdef RN_VT_COMPAT_TEST
    if (low) printf("Low delay: %d outputs before next input or drain, max %.3f ms\n", frames, longest / 1e6);
#endif
#ifdef RN_VT_DRIVER_DELAY
    printf("PASS MaxFrameDelayCount=0, %d outputs %s\n", frames,
           remoteGVA ? "before next input or drain" : "on return before drain");
    printf("Submit to callback in ms, first %.3f, following mean %.3f, maximum %.3f\n",
           first / 1e6, following / (1e6 * (frames - 1)), slowest / 1e6);
    printf("Request to first callback in ms %.3f\n", startup / 1e6);
#endif
#ifdef RN_VT_STAGED_QP
    if (checkQP) {
        checkQPSupport(cm, pictureQP);
        printf("PASS SupportsBaseFrameQP read-only, before pictures %d, after %d\n",
               rateMode != constantRate, pictureQP);
    }
#endif
    OK(VTCompressionSessionCompleteFrames(cm, kCMTimeInvalid));
    VTCompressionSessionInvalidate(cm);
    CFRelease(cm);
    CHECK(samples.count == frames);

    if (rateMode == constantRate) {
        // Low-motion pictures fit below both budgets. Verify the final
        // access units, including the filler NAL, before decoding them.
        for (int i = 0; i < frames; ++i) {
            CMSampleBufferRef sample = (__bridge CMSampleBufferRef)samples[i];
            CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
            CHECK(data);
            size_t size = CMBlockBufferGetDataLength(data);
            CHECK(size == (i < 4 ? 25000u : 12500u));
            uint8_t tail[2];
            OK(CMBlockBufferCopyDataBytes(data, size - 2, 2, tail));
            CHECK(tail[0] == 0xff && tail[1] == 0x80);
        }
        puts("PASS constant bitrate, 12 to 6 Mbit/s at 60 fps");
    }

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
#ifdef RN_VT_STAGED_QP
    if (output.layers) {
        seen = 0;
        dec = NULL;
        OK(VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)decodeSpec,
                                        (__bridge CFDictionaryRef)attrs, &cb, &dec));
        unsigned expected = 0;
        for (int i = 0; i < frames; i++) {
            if (enhancement(i)) continue;
            expected |= 1u << i;
            OK(VTDecompressionSessionDecodeFrame(dec, (__bridge CMSampleBufferRef)samples[i],
                                                   0, (void *)(intptr_t)(i + 1), NULL));
        }
        OK(VTDecompressionSessionFinishDelayedFrames(dec));
        OK(VTDecompressionSessionWaitForAsynchronousFrames(dec));
        VTDecompressionSessionInvalidate(dec);
        CFRelease(dec);
        CHECK(__atomic_load_n(&seen, __ATOMIC_RELAXED) == expected);
        puts("PASS AVC base layer alone, pixels and timestamps checked");
    }
#endif
    printf("PASS %s to %s %dx%d, %d encoded and decoded, PTS gap and keyframes checked\n",
           bgra ? "BGRA" : "NV12", codec->name, width, height, frames);
    if (pictureQP) puts("PASS staged AVC High 4.2 CABAC, slice QP and IDR sample attachments");
}

static void roundTrip(const Codec *codec, NSString *label, NSDictionary *spec, BOOL bgra, BOOL hardwareFirst) {
    runRoundTrip(codec, label, spec, bgra, hardwareFirst, defaultRate);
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

#ifdef RN_VT_LOCAL_TEST
#include "rn_vt_local_cases.h"
#endif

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
#ifdef RN_VT_LOCAL_TEST
        CHECK(!provider && !getenv("DYLD_INSERT_LIBRARIES") && !getenv("RN_VT_LOCAL_PID"));
        if (localCase(codec, @(argv[2]))) return 0;
#endif
#ifdef RN_VT_DRIVER_DELAY
        CHECK(!provider);
        if (codec == &hevc && !strcmp(argv[2], "timing")) {
            runRoundTrip(codec, @"cold HEVC timing", requireHardware(), NO, NO, timedRate);
            return 0;
        }
        BOOL both = !strcmp(argv[2], "required-gpu-low");
        if (both || !strcmp(argv[2], "required-gpu") || !strcmp(argv[2], "preferred-gpu")) {
            const char *text = getenv("RN_TEST_GPU_ID");
            CHECK(text && text[0] && strspn(text, "0123456789") == strlen(text));
            unsigned long long rid = strtoull(text, NULL, 10);
            CHECK(rid && rid != ULLONG_MAX);
            CFStringRef key = (both || !strcmp(argv[2], "required-gpu")) ?
                kVTVideoEncoderSpecification_RequiredEncoderGPURegistryID :
                kVTVideoEncoderSpecification_PreferredEncoderGPURegistryID;
            NSMutableDictionary *spec = [requireHardware() mutableCopy];
            spec[(__bridge NSString *)key] = @(rid);
            if (both) spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
            roundTrip(codec, @(argv[2]), spec, NO, NO);
            return 0;
        }
#endif
#ifdef RN_VT_COMPAT_TEST
        CHECK(!provider);
        NSString *mode = @(argv[2]);
        NSDictionary *request = compatRequest(codec, mode);
        if (request) roundTrip(codec, mode, request, [mode hasSuffix:@"-bgra"], NO);
        return 0;
#endif
#if defined(RN_VT_GVA_FIRST) || defined(RN_VT_DRIVER_DELAY)
        CHECK(!provider);
        if (!strcmp(argv[2], "low-latency")) {
            NSMutableDictionary *spec = [requireHardware() mutableCopy];
            spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
            roundTrip(codec, @"first low latency request", spec, NO, NO);
            return 0;
        }
#endif
        if (!strcmp(argv[2], "nv12") || !strcmp(argv[2], "bgra")) {
            roundTrip(codec, @"first hardware request", requireHardware(), !strcmp(argv[2], "bgra"), NO);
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
    roundTrip(codec, @"default", nil, NO, NO);
    roundTrip(codec, @"required GPU", requireGPU(rid), NO, NO);
    roundTrip(codec, @"explicit", @{
        (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: (__bridge NSString *)codec->identifier,
        (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
    }, NO, NO);
    roundTrip(codec, @"default", nil, YES, NO);
    if (direct) checkMissingGPU(codec);
    return YES;
}

static int usage(void) {
    fprintf(stderr, "usage: rn_vt_encoder_test --direct BUNDLE | --directory DIR | --system | --metal-first\n"
                    "       rn_vt_encoder_test --hardware-first h264|hevc | --list-first h264|hevc\n");
#ifdef RN_VT_STAGED_QP
    fprintf(stderr, "       rn_vt_delay_direct --picture-qp|--cbr|--layers|--timing BUNDLE | --timing-system\n");
#endif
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
                roundTrip(codec, listFirst ? @"hardware after one list" : @"hardware first", requireHardware(), NO, hardwareFirst);
                return 0;
            }
            return usage();
        }
        BOOL direct = argc == 3 && !strcmp(argv[1], "--direct");
#ifdef RN_VT_STAGED_QP
        if ((argc == 3 && !strcmp(argv[1], "--timing")) || (argc == 2 && !strcmp(argv[1], "--timing-system"))) {
            if (argc == 3) registerDirect(argv[2]);
            else {
                // Let Metal load only its installed driver. Loading another
                // Metal bundle here would duplicate its Objective-C classes.
                CHECK(copyEncoders().count);
                puts("SYSTEM timing after encoder enumeration");
            }
            for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); ++i) {
                const Codec *c = codecs[i];
                NSMutableDictionary *spec = [requireHardware() mutableCopy];
                spec[(__bridge NSString *)kVTVideoEncoderSpecification_EncoderID] = (__bridge NSString *)c->identifier;
                runRoundTrip(c, @"interactive timing", spec, NO, NO, timedRate);
                runRoundTrip(c, @"interactive timing", spec, YES, NO, timedRate);
                checkMotionTiming(c, spec);
            }
            return 0;
        }
        if (argc == 3 && !strcmp(argv[1], "--layers")) {
            registerDirect(argv[2]);
            NSDictionary *spec = @{
                (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: (__bridge NSString *)h264.identifier,
                (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
            };
            for (int bgra = 0; bgra <= 1; bgra++) {
                runRoundTrip(&h264, @"two layers", spec, bgra, NO, layerRate);
                runRoundTrip(&h264, @"two layers with external QP", spec, bgra, NO, externalLayers);
            }
            return 0;
        }
        if (argc == 3 && (!strcmp(argv[1], "--picture-qp") || !strcmp(argv[1], "--cbr"))) {
            registerDirect(argv[2]);
            RateMode mode = !strcmp(argv[1], "--cbr") ? constantRate : externalRate;
            for (size_t i = 0; i < (mode == constantRate ? 2u : 1u); ++i) {
                const Codec *codec = codecs[i];
                NSDictionary *spec = @{
                    (__bridge NSString *)kVTVideoEncoderSpecification_EncoderID: (__bridge NSString *)codec->identifier,
                    (__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES,
                };
                NSString *label = mode == constantRate ? @"hardware CBR" : @"external picture QP";
                runRoundTrip(codec, label, spec, NO, NO, mode);
                runRoundTrip(codec, label, spec, YES, NO, mode);
                if (mode == constantRate) checkMotionRate(codec, spec);
            }
            return 0;
        }
#endif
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
