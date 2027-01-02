// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// The VCN decoder that RedNaviMTLDriver registers with VideoToolbox, on the card. The driver bundle is loaded
// directly and asked to register its decoders; then plain VideoToolbox sessions are made, so VideoToolbox's own
// choice has to land on VCN. A stream made by the software encoder (B-frames, so with reordering) is decoded by
// that session and by the software decoder (hardware turned off in the decoder specification), and every frame
// has to come out identical. A second hardware session waits for its frames after every sample, which makes
// VideoToolbox finish the delayed frames each time; its output has to be identical as well.
//
//   make test-vt-decoder
//   build/rn_vt_decoder_test [--standalone|--expect-unavailable] [path/to/RedNaviMTLDriver.bundle]
// --standalone tests the independent decoder, without instantiating a Metal device.
// --expect-unavailable checks the same library in a disabled or empty bundle.
//
// The VideoToolbox entry points are looked up with dlsym: the driver that Metal loads into this process rebinds
// the GOT of non-system images, and the test is about the path that does not go through that rebinding.
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <math.h>
#include <stdio.h>
#include <stdatomic.h>
#include <unistd.h>

typedef OSStatus (*decomp_create_fn)(CFAllocatorRef, CMVideoFormatDescriptionRef, CFDictionaryRef, CFDictionaryRef,
                                     const VTDecompressionOutputCallbackRecord *, VTDecompressionSessionRef *);
typedef OSStatus (*decomp_decode_fn)(VTDecompressionSessionRef, CMSampleBufferRef, VTDecodeFrameFlags, void *,
                                     VTDecodeInfoFlags *);
typedef OSStatus (*decomp_wait_fn)(VTDecompressionSessionRef);
typedef void (*decomp_invalidate_fn)(VTDecompressionSessionRef);
typedef OSStatus (*copy_property_fn)(VTSessionRef, CFStringRef, CFAllocatorRef, void *);
typedef OSStatus (*copy_decoder_list_fn)(CFDictionaryRef, CFArrayRef *);

static decomp_create_fn p_create;
static decomp_decode_fn p_decode;
static decomp_wait_fn p_wait;
static decomp_invalidate_fn p_invalidate;
static copy_property_fn p_copy_property;

static NSMutableArray *g_samples;
static CMFormatDescriptionRef g_format;

static void encoded(void *refCon, void *frameRefCon, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sb) {
    (void)refCon; (void)frameRefCon; (void)flags;
    if (status || !sb) return;
    if (!g_format) g_format = (CMFormatDescriptionRef)CFRetain(CMSampleBufferGetFormatDescription(sb));
    [g_samples addObject:(__bridge id)sb];
}

static BOOL encode_stream(CMVideoCodecType codec, int w, int h, int frames, BOOL reorder) {
    g_samples = [NSMutableArray array];
    if (g_format) CFRelease(g_format);
    g_format = NULL;
    VTCompressionSessionRef enc = NULL;
    NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @NO};
    if (VTCompressionSessionCreate(NULL, w, h, codec, (__bridge CFDictionaryRef)spec, NULL, NULL, encoded, NULL, &enc))
        return NO;
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, reorder ? kCFBooleanTrue : kCFBooleanFalse);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@30);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(4000000));
    if (codec == kCMVideoCodecType_H264)
        VTSessionSetProperty(enc, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_High_AutoLevel);
    uint32_t seed = 12345;
    for (int i = 0; i < frames; i++) {
        CVPixelBufferRef pb = NULL;
        CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)@{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &pb);
        CVPixelBufferLockBaseAddress(pb, 0);
        uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
        const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
        for (int r = 0; r < h; r++)
            for (int c = 0; c < w; c++) {
                seed = seed * 1103515245u + 12345u;
                y[r * ys + c] = (uint8_t)(((r + 2 * i) ^ (c - 3 * i)) + ((seed >> 24) & 7));
            }
        uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
        const size_t us = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
        for (int r = 0; r < h / 2; r++)
            for (int c = 0; c < w; c++) uv[r * us + c] = (uint8_t)(128 + ((c / 2 + r + i) & 31) - 16);
        CVPixelBufferUnlockBaseAddress(pb, 0);
        VTCompressionSessionEncodeFrame(enc, pb, CMTimeMake(i, 30), CMTimeMake(1, 30), NULL, NULL, NULL);
        CVPixelBufferRelease(pb);
    }
    VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);
    return g_format && g_samples.count == (NSUInteger)frames;
}

typedef struct {
    __unsafe_unretained NSMutableDictionary *frames;   // PTS value -> NV12 bytes, packed rows
    atomic_int errors;
} Collector;

static void decoded(void *refCon, void *frameRefCon, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image,
                    CMTime pts, CMTime duration) {
    (void)duration;
    if (frameRefCon) pts = CMSampleBufferGetPresentationTimeStamp((CMSampleBufferRef)frameRefCon);
    Collector *c = refCon;
    if (status || !image) {
        if (status || !(flags & kVTDecodeInfo_FrameDropped)) c->errors++;
        return;
    }
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    const size_t w = CVPixelBufferGetWidth(image), h = CVPixelBufferGetHeight(image);
    NSMutableData *d = [NSMutableData dataWithCapacity:w * h * 3 / 2];
    for (size_t p = 0; p < 2; p++) {
        const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, p);
        const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, p);
        for (size_t r = 0; r < (p ? (h + 1) / 2 : h); r++) [d appendBytes:base + r * stride length:w];
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    @synchronized (c->frames) {
        if (c->frames[@(pts.value)]) c->errors++;
        c->frames[@(pts.value)] = d;
    }
}

// A client may be waiting for callbacks without ever requesting a VT drain.
static BOOL received(NSMutableDictionary *frames, NSUInteger target) {
    for (int i = 0; i < 400; ++i) {
        @synchronized (frames) { if (frames.count == target) return YES; }
        [NSThread sleepForTimeInterval:0.005];
    }
    return NO;
}

// Non-owning compressed input. Leave a gap between the two segments so
// CoreMedia cannot silently coalesce them. Poison both immediately on return.
static OSStatus decode_borrowed(VTDecompressionSessionRef dec, CMSampleBufferRef original,
                                VTDecodeFrameFlags flags, BOOL split, NSMutableArray *owners) {
    CMBlockBufferRef src = CMSampleBufferGetDataBuffer(original), block = NULL;
    size_t n = src ? CMBlockBufferGetDataLength(src) : 0;
    if (!n || n == SIZE_MAX) return kVTParameterErr;
    size_t first = split && n > 1 ? n / 2 : n;
    NSMutableData *storage = [NSMutableData dataWithLength:n + 1];
    if (!storage) return kVTAllocationFailedErr;
    [owners addObject:storage]; // keep poisoned bytes mapped until invalidation
    uint8_t *p = storage.mutableBytes;
    OSStatus st = CMBlockBufferCopyDataBytes(src, 0, first, p);
    if (!st) st = CMBlockBufferCreateWithMemoryBlock(NULL, p, first, kCFAllocatorNull, NULL,
                                                      0, first, 0, &block);
    if (!st && first < n) {
        st = CMBlockBufferCopyDataBytes(src, first, n - first, p + first + 1);
        if (!st) st = CMBlockBufferAppendMemoryBlock(block, p + first + 1, n - first,
                                                      kCFAllocatorNull, NULL, 0, n - first, 0);
    }
    CMSampleTimingInfo timing;
    CMSampleBufferRef sb = NULL;
    if (!st) st = CMSampleBufferGetSampleTimingInfo(original, 0, &timing);
    if (!st) st = CMSampleBufferCreateReady(NULL, block, g_format, 1, 1, &timing, 1, &n, &sb);
    if (!st) {
        NSArray *srcAttrs = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(original, false);
        NSArray *dstAttrs = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sb, true);
        if (srcAttrs.count) [(NSMutableDictionary *)dstAttrs.firstObject addEntriesFromDictionary:srcAttrs.firstObject];
        st = p_decode(dec, sb, flags, NULL, NULL);
        memset(p, 0xa5, n + 1);
    }
    if (sb) CFRelease(sb);
    if (block) CFRelease(block);
    return st;
}

// Mode 0 uses temporal processing, mode 1 waits after every sample. Mode 2
// mimics a browser. It supplies no timing or NotSync attachments, pauses
// inside a GOP and expects the last callback before it asks VT to wait.
// Mode 3 closes a short preview with asynchronous frames still pending.
// Modes 4 and 5 reuse external packet memory. Mode 5 also seeks back to the
// initial keyframe after draining the first seventeen access units.
static NSDictionary *decode_stream(BOOL hardware, int mode, BOOL *usedHardware, int *errors) {
    NSMutableDictionary *frames = [NSMutableDictionary dictionary];   // keeps the dictionary the callbacks fill alive
    Collector c = {.frames = frames, .errors = 0};
    VTDecompressionOutputCallbackRecord cb = {decoded, &c};
    NSDictionary *spec = hardware ? nil : @{
        (__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO};
    NSDictionary *dest = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:
                               @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)};
    VTDecompressionSessionRef dec = NULL;
    OSStatus st = p_create(NULL, g_format, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)dest, &cb, &dec);
    if (st || !dec) {
        printf("  session create failed: %d\n", (int)st);
        *errors = 1;
        return nil;
    }
    CFBooleanRef hw = NULL;
    *usedHardware = p_copy_property(dec, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw) == noErr &&
                    hw && CFBooleanGetValue(hw);
    if (hw) CFRelease(hw);
    const VTDecodeFrameFlags flags = mode == 0 || mode >= 4
        ? (kVTDecodeFrame_EnableAsynchronousDecompression | kVTDecodeFrame_EnableTemporalProcessing)
        : kVTDecodeFrame_EnableAsynchronousDecompression;
    NSUInteger submitted = 0;
    __attribute__((objc_precise_lifetime)) NSMutableArray *owners = [NSMutableArray array];
    BOOL seek = mode == 5;
    for (NSUInteger i = 0; i < g_samples.count; ++i) {
        if (seek && i == 17) {
            if (p_wait(dec) || frames.count != i) { ++c.errors; break; }
            [frames removeAllObjects];
            seek = NO;
            i = 0;
        }
        CMSampleBufferRef original = (__bridge CMSampleBufferRef)g_samples[i];
        CMSampleBufferRef bare = NULL;
        if (mode == 2 || mode == 3) {
            size_t size = CMSampleBufferGetTotalSampleSize(original);
            if (CMSampleBufferCreateReady(NULL, CMSampleBufferGetDataBuffer(original), g_format,
                                          1, 0, NULL, 1, &size, &bare) != noErr) {
                ++c.errors;
                break;
            }
        }
        st = mode >= 4 ? decode_borrowed(dec, original, flags, i % 2, owners)
                       : p_decode(dec, bare ? bare : original, flags, bare ? (void *)original : NULL, NULL);
        if (bare) CFRelease(bare);
        if (st) c.errors++;
        ++submitted;
        if (mode == 3 && submitted == 7) break;
        if (mode == 1 && p_wait(dec)) ++c.errors;
        if (mode == 2 && (submitted == 17 || submitted == g_samples.count) && !received(frames, submitted)) {
            printf("  callback timeout after %lu samples before explicit drain\n", (unsigned long)submitted);
            ++c.errors;
        }
    }
    if (mode == 3) {
        // A lost frame leaves VT waiting forever inside Invalidate.
        printf("  invalidating a preview after %lu samples without a prior wait\n", (unsigned long)submitted);
        alarm(10);
        p_invalidate(dec);
        alarm(0);
        if (submitted != 7 || frames.count != submitted) ++c.errors;
    } else {
        if (p_wait(dec)) ++c.errors;
        p_invalidate(dec);
    }
    CFRelease(dec);
    *errors = c.errors;
    return frames;
}

static uint64_t vcn_submits(void) {
    io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("RedNaviAccel2"));
    if (!accel) return 0;
    CFTypeRef stats = IORegistryEntryCreateCFProperty(accel, CFSTR("PerformanceStatistics"), NULL, 0);
    IOObjectRelease(accel);
    uint64_t v = 0;
    if (stats && CFGetTypeID(stats) == CFDictionaryGetTypeID()) {
        NSNumber *n = ((__bridge NSDictionary *)stats)[@"VCN Submits"];
        v = n.unsignedLongLongValue;
    }
    if (stats) CFRelease(stats);
    return v;
}

static int compare(const char *what, NSDictionary *ref, NSDictionary *got, NSUInteger expected) {
    if (ref.count != expected || got.count != expected) {
        printf("  %s: %lu frames, the software decoder %lu, the stream %lu\n", what, (unsigned long)got.count,
               (unsigned long)ref.count, (unsigned long)expected);
        return 1;
    }
    unsigned differing = 0;
    double worst = INFINITY;
    for (NSNumber *pts in ref) {
        NSData *a = ref[pts], *b = got[pts];
        if (b && [a isEqualToData:b]) continue;
        differing++;
        if (!b || a.length != b.length) { worst = 0; continue; }
        const uint8_t *x = a.bytes, *y = b.bytes;
        double se = 0;
        for (NSUInteger i = 0; i < a.length; i++) se += (double)(x[i] - y[i]) * (x[i] - y[i]);
        const double psnr = se ? 10 * log10(255.0 * 255.0 * a.length / se) : INFINITY;
        if (psnr < worst) worst = psnr;
    }
    if (differing) printf("  %s: %u of %lu frames differ from the software decoder (worst PSNR %.1f dB)\n", what,
                          differing, (unsigned long)expected, worst);
    else printf("  %s: %lu frames identical to the software decoder\n", what, (unsigned long)expected);
    return differing ? 1 : 0;
}

static int run_codec(CMVideoCodecType codec, const char *name, BOOL reorder) {
    if (!encode_stream(codec, 1280, 720, 90, reorder)) {
        printf("%s: the software encoder is not available, skipped\n", name);
        return 0;
    }
    printf("%s%s: %lu samples, 1280x720\n", name, reorder ? " with B-frames" : " without reordering",
           (unsigned long)g_samples.count);
    BOOL hwRef = NO, hw0 = NO, hw1 = NO;
    int errRef = 0, err0 = 0, err1 = 0;
    NSDictionary *ref = decode_stream(NO, 0, &hwRef, &errRef);
    BOOL hw3 = NO;
    int err3 = 0;
    NSDictionary *preview = decode_stream(YES, 3, &hw3, &err3);
    const uint64_t before = vcn_submits();
    NSDictionary *got0 = decode_stream(YES, 0, &hw0, &err0);
    const uint64_t middle = vcn_submits();
    NSDictionary *got1 = decode_stream(YES, 1, &hw1, &err1);
    const uint64_t after = vcn_submits();
    printf("  VCN submissions: %llu with temporal processing, %llu with a wait after every sample\n",
           (unsigned long long)(middle - before), (unsigned long long)(after - middle));
    int fail = 0;
    if (!hw3 || err3) {
        printf("  preview invalidation failed: hardware %d, errors %d, frames %lu\n",
               hw3, err3, (unsigned long)preview.count);
        fail = 1;
    }
    if (hwRef) { printf("  the reference session reports hardware decoding\n"); fail = 1; }
    if (!hw0 || !hw1) { printf("  VideoToolbox did not choose the hardware decoder (%d, %d)\n", hw0, hw1); fail = 1; }
    if (errRef || err0 || err1) { printf("  decode errors: reference %d, hardware %d, hardware with waits %d\n", errRef, err0, err1); fail = 1; }
    fail |= compare("hardware, temporal processing", ref, got0, g_samples.count);
    fail |= compare("hardware, wait after every sample", ref, got1, g_samples.count);
    BOOL hw2 = NO;
    int err2 = 0;
    NSDictionary *got2 = decode_stream(YES, 2, &hw2, &err2);
    const uint64_t extra = vcn_submits() - after;
    printf("  VCN submissions for browser pause and resume: %llu\n", (unsigned long long)extra);
    if (!hw2 || err2 || !extra || extra > 2 * g_samples.count) fail = 1;
    fail |= compare("hardware, callbacks without VT drain", ref, got2, g_samples.count);
    int results[2] = {0};
    int *status = results;
    uint64_t start = vcn_submits();
    dispatch_apply(2, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
        @autoreleasepool {
            BOOL hw = NO;
            int errors = 0;
            NSDictionary *got = decode_stream(YES, 4 + (int)i, &hw, &errors);
            status[i] = compare(i ? "borrowed input with seek" : "borrowed input", ref, got, g_samples.count);
            if (!hw || errors) status[i] = 1;
        }
    });
    if (vcn_submits() <= start || results[0] || results[1]) fail = 1;
    if (after == before) { printf("  no VCN submission was counted\n"); fail = 1; }
    printf("%s: %s\n", name, fail ? "FAIL" : "ok");
    return fail;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        BOOL disabled = argc > 1 && !strcmp(argv[1], "--expect-unavailable");
        BOOL standalone = disabled || (argc > 1 && !strcmp(argv[1], "--standalone"));
        if (standalone) { argc--; argv++; }
        const char *bundle = argc > 1 ? argv[1] : "build/Release/RedNaviMTLDriver.bundle";
        NSString *exe = [@(bundle) stringByAppendingPathComponent:standalone ?
            @"Contents/MacOS/librn_vcn.dylib" : @"Contents/MacOS/RedNaviMTLDriver"];
        void *driver = dlopen(exe.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        if (!driver) { printf("cannot load %s: %s\n", exe.UTF8String, dlerror()); return 2; }
        uint32_t (*registerDecoders)(void) = (uint32_t (*)(void))dlsym(driver, "RedNaviVTRegisterDecoders");
        p_create = (decomp_create_fn)dlsym(RTLD_DEFAULT, "VTDecompressionSessionCreate");
        p_decode = (decomp_decode_fn)dlsym(RTLD_DEFAULT, "VTDecompressionSessionDecodeFrame");
        p_wait = (decomp_wait_fn)dlsym(RTLD_DEFAULT, "VTDecompressionSessionWaitForAsynchronousFrames");
        p_invalidate = (decomp_invalidate_fn)dlsym(RTLD_DEFAULT, "VTDecompressionSessionInvalidate");
        p_copy_property = (copy_property_fn)dlsym(RTLD_DEFAULT, "VTSessionCopyProperty");
        copy_decoder_list_fn copyList = (copy_decoder_list_fn)dlsym(RTLD_DEFAULT, "VTCopyVideoDecoderList");
        if (!registerDecoders || !p_create || !p_decode || !p_wait || !p_invalidate || !p_copy_property) {
            printf("missing entry points\n");
            return 2;
        }
        const uint32_t mask = registerDecoders();
        printf("registered codec mask 0x%x\n", mask);
        if (registerDecoders() != mask) { printf("FAIL: unstable codec registration\n"); return 1; }
        if (disabled) { printf("%s\n", mask ? "FAIL: decoder should be unavailable" : "PASS"); return mask != 0; }
        if (!(mask & 1u)) { printf("FAIL: no H.264 decoder was registered\n"); return 1; }
        CFArrayRef list = NULL;
        if (copyList && copyList(NULL, &list) == noErr && list) {
            for (NSDictionary *d in (__bridge NSArray *)list)
                if ([d[@"DecoderID"] hasPrefix:@"org.rednavi."])
                    printf("  %s hardware=%s rating=%s\n", [d[@"DecoderID"] UTF8String],
                           [[d[@"IsHardwareAccelerated"] description] UTF8String],
                           [[d[@"PerformanceRating"] description] UTF8String]);
            CFRelease(list);
        }
        int fail = run_codec(kCMVideoCodecType_H264, "H.264", YES);
        fail |= run_codec(kCMVideoCodecType_H264, "H.264", NO);
        if (mask & 2u) fail |= run_codec(kCMVideoCodecType_HEVC, "HEVC", YES);
        printf("%s\n", fail ? "FAIL" : "PASS");
        return fail;
    }
}
