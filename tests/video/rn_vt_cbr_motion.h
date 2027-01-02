// SPDX-License-Identifier: BSD-3-Clause
// The short round trips check padding and decoding. A padded stream alone
// cannot show whether a changed bitrate actually reached the encoder.
#ifndef RN_VT_CBR_MOTION_H
#define RN_VT_CBR_MOTION_H

typedef struct {
    BOOL hevc, unbounded;
    unsigned interval;
    int count;
    size_t total, coded;
} MotionWindow;

static void countMotionBytes(void *opaque, void *ticket, OSStatus status,
                             VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    MotionWindow *window = opaque;
    CHECK(!status && sample && !(flags & kVTEncodeInfo_FrameDropped));
    CHECK((intptr_t)ticket == window->count);
    CHECK(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sample), CMTimeMake(window->count, 30)) == 0);
    if (window->unbounded || window->interval) {
        NSArray *attrs = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
        CHECK(attrs.count == 1);
        BOOL delta = [attrs[0][(__bridge NSString *)kCMSampleAttachmentKey_NotSync] boolValue];
        CHECK(delta == (window->interval ? window->count % window->interval != 0 : window->count != 0));
    }
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    CHECK(data);
    size_t length = CMBlockBufferGetDataLength(data);
    CHECK(length >= 5);
    window->total += length;
    for (size_t pos = 0; pos < length;) {
        uint8_t header[5];
        CHECK(length - pos >= sizeof(header));
        OK(CMBlockBufferCopyDataBytes(data, pos, sizeof(header), header));
        uint32_t size;
        memcpy(&size, header, sizeof(size));
        size = CFSwapInt32BigToHost(size);
        CHECK(size >= (window->hevc ? 2u : 1u) && size <= length - pos - 4);
        unsigned type = window->hevc ? (header[4] >> 1) & 63 : header[4] & 31;
        if (window->hevc ? type <= 31 : (type == 1 || type == 5)) {
            if (window->unbounded || window->interval) {
                BOOL idr = window->hevc ? type == 19 || type == 20 : type == 5;
                CHECK(idr == (window->interval ? window->count % window->interval == 0 : window->count == 0));
            }
            window->coded += 4ull + size;
        }
        pos += 4ull + size;
    }
    ++window->count;
}

static void motionRun(const Codec *codec, NSDictionary *spec, CFStringRef hint, unsigned interval) {
    MotionWindow window = {.hevc = codec->type == kCMVideoCodecType_HEVC,
        .interval = interval, .unbounded = (hint && !interval) ||
            [spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] boolValue]};
    VTCompressionSessionRef session = NULL;
    OK(VTCompressionSessionCreate(NULL, 1280, 720, codec->type, (__bridge CFDictionaryRef)spec,
                                  NULL, NULL, countMotionBytes, &window, &session));
    CFTypeRef value = NULL;
    OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, NULL, &value));
    CHECK(value && CFEqual(value, codec->identifier));
    CFRelease(value);
    value = NULL;
    OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &value));
    CHECK(value == kCFBooleanTrue);
    CFRelease(value);
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue));
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse));
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxFrameDelayCount, (__bridge CFNumberRef)@0));
    OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@30));
    if (hint) {
        OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@0));
        if (CFEqual(hint, kVTCompressionPropertyKey_SuggestedLookAheadFrameCount))
            OK(VTSessionSetProperty(session, hint, (__bridge CFNumberRef)@0));
        else
            OK(VTSessionSetProperty(session, hint, interval ? kCFBooleanFalse : kCFBooleanTrue));
    } else if (!window.unbounded)
        OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)@1000));
    CVPixelBufferRef image = NULL;
    OK(CVPixelBufferCreate(NULL, 1280, 720, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &image));
    uint32_t seed = 0x46182;
    for (int i = 0; i < 240; ++i) @autoreleasepool {
        if (i == 0 || i == 120)
            OK(VTSessionSetProperty(session, kVTCompressionPropertyKey_ConstantBitRate,
                                    (__bridge CFNumberRef)(i ? @4000000 : @8000000)));
        OK(CVPixelBufferLockBaseAddress(image, 0));
        size_t pitch = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, 0);
        for (int y = 0; y < 720; ++y) {
            for (int x = 0; x < 1280; ++x) {
                seed = 1664525u * seed + 1013904223u;
                base[y * pitch + x] = 40 + ((x + y + 2 * i) & 127) + (seed >> 26);
            }
        }
        memset(CVPixelBufferGetBaseAddressOfPlane(image, 1), 128, CVPixelBufferGetBytesPerRowOfPlane(image, 1) * 360);
        OK(CVPixelBufferUnlockBaseAddress(image, 0));
        OK(VTCompressionSessionEncodeFrame(session, image, CMTimeMake(i, 30), CMTimeMake(1, 30),
                                          NULL, (void *)(intptr_t)i, NULL));
        CHECK(window.count == i + 1);
        if (window.count % 30) continue;
        double coded = window.coded * 8e-6, total = window.total * 8e-6;
        printf("%s second %d total %.4f VCL %.4f Mbit/s\n", codec->name, window.count / 30, total, coded);
        // Allow startup and one second at a rate change. On this noisy
        // input, require VCL alone to settle within 10% of each target.
        if (window.count % 120 != 30) {
            double target = window.count <= 120 ? 8 : 4;
            CHECK(coded >= 0.9 * target && total <= 1.1 * target);
        }
        window.total = window.coded = 0;
    }
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    CVPixelBufferRelease(image);
    printf("PASS %s hardware CBR on 240 moving pictures, 8 to 4 Mbit/s\n", codec->name);
}

static void checkMotionRate(const Codec *codec, NSDictionary *spec) {
    motionRun(codec, spec, NULL, 0);
}

#ifdef RN_VT_STAGED_QP
static void checkMotionTiming(const Codec *codec, NSDictionary *spec) {
    motionRun(codec, spec, CFSTR("LowLatencyMode"), 0);
    motionRun(codec, spec, kVTCompressionPropertyKey_SuggestedLookAheadFrameCount, 0);
    motionRun(codec, spec, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, 0);
    motionRun(codec, spec, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, 60);
    printf("PASS %s low latency mode, zero lookahead, speed hint and ordinary 60-picture GOP\n", codec->name);
}
#endif

#endif
