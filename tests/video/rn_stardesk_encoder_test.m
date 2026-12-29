// SPDX-License-Identifier: BSD-3-Clause
// A process-local client of the RedNavi VideoToolbox bridge. All input is
// synthetic, so this test needs neither screen access nor a streaming peer.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

typedef OSStatus (*RegisterEncoders)(void);
typedef struct rn_m2v_device rn_m2v_device;
typedef int (*OpenRuntime)(const char *, const char *, const char *, rn_m2v_device **, char *, size_t);
typedef void (*CloseRuntime)(rn_m2v_device *);
enum { width = 1920, height = 1080, fps = 60, frameCount = 8, forcedKeyframe = 4 };

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define OK(x) do { OSStatus status_ = (x); if (status_) { fprintf(stderr, "FAIL line %d: %s returned %d\n", __LINE__, #x, status_); exit(1); } } while (0)

typedef struct {
    NSMutableArray *samples;
    dispatch_semaphore_t ready;
    CMVideoCodecType codec;
} EncodeOutput;

typedef struct {
    CMVideoCodecType codec;
    OSType inputFormat;
    BOOL requireHardware;
    BOOL useHandler;
} EncodeCase;

static CMTime timestamp(int index) {
    return CMTimeMake(3000 + index + (index >= 3 ? 2 : 0), fps);
}

static int stripeStart(int index) { return 160 * index; }

static CVPixelBufferRef makeFrame(int index, OSType format, NSDictionary *attributes) {
    CVPixelBufferRef image = NULL;
    OK(CVPixelBufferCreate(NULL, width, height, format, (__bridge CFDictionaryRef)attributes, &image));
    OK(CVPixelBufferLockBaseAddress(image, 0));
    if (format == kCVPixelFormatType_32BGRA) {
        uint8_t *pixels = CVPixelBufferGetBaseAddress(image);
        size_t stride = CVPixelBufferGetBytesPerRow(image);
        const uint32_t dark = 0xff282828, light = 0xffd6d6d6;
        memset_pattern4(pixels, &dark, stride * height);
        for (int row = 0; row < height; row++)
            memset_pattern4(pixels + row * stride + 4 * stripeStart(index), &light, 4 * 128);
    } else {
        uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
        size_t lumaStride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        memset(luma, 50, lumaStride * height);
        for (int row = 0; row < height; row++)
            memset(luma + row * lumaStride + stripeStart(index), 200, 128);
        memset(CVPixelBufferGetBaseAddressOfPlane(image, 1), 128,
               CVPixelBufferGetBytesPerRowOfPlane(image, 1) * (height / 2));
    }
    OK(CVPixelBufferUnlockBaseAddress(image, 0));
    return image;
}

static void encoded(void *context, void *source, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    OK(status);
    EncodeOutput *output = context;
    int index = (int)(intptr_t)source - 1;
    CHECK(index >= 0 && index < frameCount && !(flags & kVTEncodeInfo_FrameDropped));
    CHECK(sample && CMSampleBufferDataIsReady(sample) && CMSampleBufferGetNumSamples(sample) == 1);
    CHECK(CMSampleBufferGetTotalSampleSize(sample) > 0);
    CHECK(!CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), timestamp(index)));
    CHECK(!CMTimeCompare(CMSampleBufferGetDuration(sample), CMTimeMake(1, fps)));
    CMTime dts = CMSampleBufferGetDecodeTimeStamp(sample);
    CHECK(!CMTIME_IS_VALID(dts) || !CMTimeCompare(dts, timestamp(index)));
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    CHECK(format && CMFormatDescriptionGetMediaSubType(format) == output->codec);
    NSArray *attachments = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
    // Streaming clients inspect the attachment dictionary without creating one.
    CHECK(attachments.count == 1);
    BOOL sync = attachments.firstObject[(__bridge NSString *)kCMSampleAttachmentKey_NotSync] == nil;
    CHECK(sync == (index == 0 || index == forcedKeyframe));

    @synchronized (output->samples) {
        CHECK(output->samples.count == (NSUInteger)index);
        [output->samples addObject:(__bridge id)sample];
    }
    dispatch_semaphore_signal(output->ready);
}

static void decoded(void *context, void *source, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image,
                    CMTime pts, CMTime duration) {
    (void)duration;
    OK(status);
    int index = (int)(intptr_t)source - 1;
    CHECK(index >= 0 && index < frameCount && image && !(flags & kVTDecodeInfo_FrameDropped));
    CHECK(!CMTimeCompare(pts, timestamp(index)));
    CHECK(CVPixelBufferGetWidth(image) == width && CVPixelBufferGetHeight(image) == height);
    CHECK(CVPixelBufferGetPixelFormatType(image) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    OK(CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    const uint8_t *row = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0) +
                         (height / 2) * CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    CHECK(abs(row[stripeStart(index) + 64] - 200) < 13 && abs(row[1800] - 50) < 13);
    if (index > 0) CHECK(abs(row[stripeStart(index - 1) + 64] - 50) < 13);
    OK(CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    unsigned previous = __atomic_fetch_or((unsigned *)context, 1u << index, __ATOMIC_RELAXED);
    CHECK(!(previous & (1u << index)));
}

static void checkDecode(NSArray *samples) {
    unsigned seen = 0;
    VTDecompressionOutputCallbackRecord callback = {decoded, &seen};
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)samples[0]);
    NSDictionary *spec = @{(__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO};
    NSDictionary *pixelAttributes = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
    };
    VTDecompressionSessionRef session = NULL;
    OK(VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec,
                                    (__bridge CFDictionaryRef)pixelAttributes, &callback, &session));
    for (int index = 0; index < frameCount; index++)
        OK(VTDecompressionSessionDecodeFrame(session, (__bridge CMSampleBufferRef)samples[index], 0,
                                             (void *)(intptr_t)(index + 1), NULL));
    OK(VTDecompressionSessionFinishDelayedFrames(session));
    OK(VTDecompressionSessionWaitForAsynchronousFrames(session));
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);
    CHECK(__atomic_load_n(&seen, __ATOMIC_RELAXED) == (1u << frameCount) - 1);
}

static BOOL roundTrip(EncodeCase test) {
    BOOL h264 = test.codec == kCMVideoCodecType_H264;
    const char *codecName = h264 ? "H.264" : "HEVC";
    const char *inputName = test.inputFormat == kCVPixelFormatType_32BGRA ? "BGRA" : "NV12";
    NSMutableDictionary *spec = [@{
        (__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @YES,
    } mutableCopy];
    if (test.requireHardware)
        spec[(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = @YES;
    NSDictionary *pixelAttributes = @{
        (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(test.inputFormat),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
    };
    EncodeOutput output = {[NSMutableArray array], dispatch_semaphore_create(0), test.codec};
    VTCompressionSessionRef session = NULL;
    OSStatus status = VTCompressionSessionCreate(NULL, width, height, test.codec,
                                                 (__bridge CFDictionaryRef)spec,
                                                 (__bridge CFDictionaryRef)pixelAttributes, NULL,
                                                 test.useHandler ? NULL : encoded,
                                                 test.useHandler ? NULL : &output, &session);
    printf("%s to %s low latency, %s, RequireHardware %s, create status %d\n",
           inputName, codecName, test.useHandler ? "per-frame handler" : "callback",
           test.requireHardware ? "true" : "unset", status);
    if (status) return NO;
    CHECK(session);

    CFTypeRef value = NULL;
    OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &value));
    CHECK(value == kCFBooleanTrue);
    CFRelease(value);
    value = NULL;
    OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, NULL, &value));
    NSString *encoder = CFBridgingRelease(value);
    printf("Encoder %s, hardware active\n", encoder.UTF8String ?: "(missing)");
    CHECK([encoder isEqualToString:(h264 ? @"org.rednavi.vcn4.h264" : @"org.rednavi.vcn4.hevc")]);

    // A generic settings pass must not cancel an explicit low-delay request.
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime,
                            test.useHandler ? kCFBooleanFalse : kCFBooleanTrue));
    value = NULL;
    OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_RealTime, NULL, &value));
    CHECK(value == kCFBooleanTrue);
    CFRelease(value);
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse));
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(fps)));
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@8000000));
    OK(VTCompressionSessionPrepareToEncodeFrames(session));

    NSDictionary *force = @{(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES};
    EncodeOutput *context = &output;
    uint64_t first = 0, later = 0;
    for (int index = 0; index < frameCount; index++) {
        CVPixelBufferRef image = makeFrame(index, test.inputFormat, pixelAttributes);
        VTEncodeInfoFlags flags = 0;
        CFDictionaryRef props = index == forcedKeyframe ? (__bridge CFDictionaryRef)force : NULL;
        void *source = (void *)(intptr_t)(index + 1);
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (test.useHandler) {
            OK(VTCompressionSessionEncodeFrameWithOutputHandler(session, image, timestamp(index),
                CMTimeMake(1, fps), props, &flags, ^(OSStatus code, VTEncodeInfoFlags info, CMSampleBufferRef sample) {
                    encoded(context, source, code, info, sample);
                }));
        } else {
            OK(VTCompressionSessionEncodeFrame(session, image, timestamp(index), CMTimeMake(1, fps),
                                                props, source, &flags));
        }
        CVPixelBufferRelease(image);
        CHECK(!(flags & kVTEncodeInfo_FrameDropped));
        // A streaming client needs each frame before submitting another or flushing.
        if (dispatch_semaphore_wait(output.ready, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC))) {
            fprintf(stderr, "FAIL %s to %s: no callback for frame %d within 2 seconds\n", inputName, codecName, index);
            exit(1);
        }
        uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
        if (!index) first = elapsed;
        else later += elapsed;
    }
    printf("Submit to receipt: first %.2f ms, following mean %.2f ms\n",
           first / 1e6, later / (1e6 * (frameCount - 1)));
    OK(VTCompressionSessionCompleteFrames(session, kCMTimeInvalid));
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    CHECK(output.samples.count == frameCount);
    checkDecode(output.samples);
    printf("PASS %dx%d %s to %s at %d fps settings, %d frames delivered before drain and decoded\n",
           width, height, inputName, codecName, fps, frameCount);
    return YES;
}

// Startup probes alone can succeed even if they made subsequent Metal
// creation impossible. Open the bundled runtime after the same probe, then
// keep it open during encoding and check it can be reopened afterwards.
static rn_m2v_device *openRuntime(OpenRuntime open, NSString *vk) {
    char error[512] = {0};
    rn_m2v_device *device = NULL;
    int rc = open([vk stringByAppendingPathComponent:@"libvulkan.1.dylib"].fileSystemRepresentation,
                  [vk stringByAppendingPathComponent:@"libvulkan_radeon.dylib"].fileSystemRepresentation,
                  NULL, &device, error, sizeof(error));
    if (rc) fprintf(stderr, "Metal runtime failed after encoder registration: %s\n", error);
    CHECK(rc == 0 && device);
    return device;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || argv[1][0] != '/') {
            fprintf(stderr, "usage: rn_stardesk_encoder_test /absolute/path/to/encoder.dylib\n");
            return 2;
        }
        alarm(30);
        setbuf(stdout, NULL);
        NSString *mac = @(argv[1]).stringByDeletingLastPathComponent;
        NSString *vk = [mac.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"Resources/vk"];
        void *runtime = dlopen([mac stringByAppendingPathComponent:@"librn_m2v.dylib"].fileSystemRepresentation,
                               RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!runtime) fprintf(stderr, "Metal runtime: %s\n", dlerror());
        CHECK(runtime);
        OpenRuntime open = (OpenRuntime)dlsym(runtime, "rn_m2v_open");
        CloseRuntime close = (CloseRuntime)dlsym(runtime, "rn_m2v_close");
        CHECK(open && close);
        void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);
        if (!library) {
            fprintf(stderr, "dlopen %s: %s\n", argv[1], dlerror());
            return 1;
        }
        RegisterEncoders registerEncoders = (RegisterEncoders)dlsym(library, "RedNaviVTRegisterEncoders");
        if (!registerEncoders) {
            fprintf(stderr, "dlsym RedNaviVTRegisterEncoders: %s\n", dlerror());
            return 1;
        }
        // Keep the process-local module loaded and verify idempotent registration.
        OK(registerEncoders());
        OK(registerEncoders());
        rn_m2v_device *device = openRuntime(open, vk);
        const EncodeCase cases[] = {
            {kCMVideoCodecType_H264, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NO, NO},
            {kCMVideoCodecType_H264, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, YES, NO},
            {kCMVideoCodecType_H264, kCVPixelFormatType_32BGRA, YES, NO},
            {kCMVideoCodecType_HEVC, kCVPixelFormatType_32BGRA, YES, NO},
            {kCMVideoCodecType_H264, kCVPixelFormatType_32BGRA, NO, YES},
            {kCMVideoCodecType_HEVC, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, YES, YES},
        };
        BOOL allPassed = YES;
        for (size_t index = 0; index < sizeof(cases) / sizeof(cases[0]); index++)
            allPassed &= roundTrip(cases[index]);
        close(device);
        close(openRuntime(open, vk));
        puts("PASS bundled Metal runtime opened after VCN probe and reopened after streaming");
        return allPassed ? 0 : 1;
    }
}
