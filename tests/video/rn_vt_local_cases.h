// SPDX-License-Identifier: BSD-3-Clause
// Standard framework imports only. The very same executable also runs
// without the launcher. The installed-driver test keeps its own ID checks.
#define SPEC(k) ((__bridge NSString *)kVTVideoEncoderSpecification_##k)
#include "rn_vt_cbr_motion.h"

static void rejectedRequest(const Codec *codec, NSDictionary *spec) {
    VTCompressionSessionRef session = NULL;
    OSStatus rc = VTCompressionSessionCreate(NULL, width, height, codec->type, (__bridge CFDictionaryRef)spec,
                                             NULL, NULL, NULL, NULL, &session);
    CHECK(rc && !session);
    printf("rejected %d\n", rc);
}

static BOOL localCase(const Codec *stock, NSString *mode) {
    const char *value = getenv("RN_TEST_GPU_ID");
    CHECK(value && *value);
    uint64_t rid = strtoull(value, NULL, 10);
    CHECK(rid);
    BOOL avc = stock == &h264;
    Codec local = *stock;
    local.identifier = avc ? CFSTR("org.rednavi.vcn.local.h264") : CFSTR("org.rednavi.vcn.local.hevc");
    NSString *gva = avc ? (__bridge NSString *)GVA_H264_ID : @"com.apple.videotoolbox.videoencoder.hevc.gva";
    NSString *gpu = SPEC(RequiredEncoderGPURegistryID), *low = SPEC(EnableLowLatencyRateControl);
    NSString *name = SPEC(EncoderID);
    if ([mode isEqual:@"invalid"]) {
        rejectedRequest(stock, @{gpu:@(rid ^ 1), low:@YES});
        rejectedRequest(stock, @{name:@"unknown.vendor.encoder", low:@YES});
        rejectedRequest(stock, @{name:[NSString stringWithFormat:@"%@.%llx", gva, rid ^ 1], low:@YES});
        rejectedRequest(stock, @{SPEC(EnableHardwareAcceleratedVideoEncoder):@NO, low:@YES});
        puts("PASS unmatched GPU, encoder, stale slot and software-only constraints");
        return YES;
    }
    NSMutableDictionary *spec = [requireHardware() mutableCopy];
    if ([mode isEqual:@"motion"]) {
        spec[low] = @YES;
        spec[gpu] = @(rid);
        checkMotionRate(&local, spec);
        return YES;
    }
    if ([mode isEqual:@"apple-gpu"]) {
        spec[name] = gva;
        spec[gpu] = @(rid);
        roundTrip(stock, mode, spec, NO, NO);
        return YES;
    }
    if (![mode isEqual:@"low-latency"] && ![mode isEqual:@"required-gpu-low"] &&
        ![mode isEqual:@"slot-gpu-low-bgra"] && ![mode isEqual:@"query-gpu-low"] &&
        ![mode isEqual:@"mixed"] && ![mode isEqual:@"concurrent"]) return NO;
    spec[low] = @YES;
    if (![mode isEqual:@"low-latency"]) spec[gpu] = @(rid);
    if ([mode hasPrefix:@"slot"]) spec[name] = [NSString stringWithFormat:@"%@.%llx", gva, rid];
    if ([mode isEqual:@"query-gpu-low"]) {
        spec[name] = gva;
        CFStringRef actual = NULL;
        CFDictionaryRef keys = NULL;
        OK(VTCopySupportedPropertyDictionaryForEncoder(width, height, stock->type, (__bridge CFDictionaryRef)spec,
                                                        &actual, &keys));
        CHECK(actual && CFEqual(actual, local.identifier) && keys);
        CHECK(CFDictionaryContainsKey(keys, kVTCompressionPropertyKey_MaxFrameDelayCount));
        CHECK(CFDictionaryContainsKey(keys, kVTCompressionPropertyKey_ConstantBitRate));
        CFRelease(actual);
        CFRelease(keys);
        puts("PASS query before session");
    }
    NSDictionary *saved = [spec copy];
    if ([mode isEqual:@"concurrent"]) {
        dispatch_apply(2, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t i) {
            @autoreleasepool {
                Codec pair = *codecs[i];
                pair.identifier = i ? CFSTR("org.rednavi.vcn.local.hevc") : CFSTR("org.rednavi.vcn.local.h264");
                roundTrip(&pair, mode, saved, NO, NO);
            }
        });
        return YES;
    }
    roundTrip(&local, mode, spec, [mode hasSuffix:@"bgra"], NO);
    CHECK([spec isEqual:saved]);
    if ([mode isEqual:@"mixed"]) {
        roundTrip(stock, @"ordinary after low", requireHardware(), NO, NO);
        roundTrip(stock, @"GPU after low", @{gpu:@(rid), SPEC(RequireHardwareAcceleratedVideoEncoder):@YES}, NO, NO);
        roundTrip(&local, @"low again", spec, NO, NO);
    }
    return YES;
}
#undef SPEC
