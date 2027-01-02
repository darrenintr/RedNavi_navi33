// SPDX-License-Identifier: BSD-3-Clause
// Included only by the separate compatibility client.
#pragma once
#define VT_SPEC(key) ((__bridge NSString *)kVTVideoEncoderSpecification_##key)

static void checkBool(VTCompressionSessionRef session, CFStringRef key, CFBooleanRef expected) {
    CFTypeRef result = NULL;
    OK(VTSessionCopyProperty(session, key, NULL, &result));
    CHECK(result == expected);
    CFRelease(result);
}

static VTCompressionSessionRef createCompat(const Codec *codec, NSDictionary *spec, NSDictionary *input,
                                             VTCompressionOutputCallback callback, EncodeOutput *out) {
    VTCompressionSessionRef cm = NULL;
    NSDictionary *unchanged = [spec copy];
    RNVTSelection report = {0};
    OK(RNVTCompressionSessionCreateWithInfo(NULL, width, height, codec->type, (__bridge CFDictionaryRef)spec,
                                           (__bridge CFDictionaryRef)input, NULL, callback, out, &cm, &report));
    uint32_t flags = RNVTNativeEncoder;
    if ([spec[VT_SPEC(EncoderID)] hasPrefix:@"com.apple."]) flags |= RNVTReplacedAppleGVA;
    if (spec[VT_SPEC(RequiredEncoderGPURegistryID)]) flags |= RNVTMatchedRequiredGPU;
    if ([spec[VT_SPEC(EnableLowLatencyRateControl)] boolValue]) flags |= RNVTLowDelay;
    CHECK(cm && [unchanged isEqual:spec] && report.flags == flags && !report.reserved);
    CHECK(report.gpuRegistryID && report.gpuRegistryID == RNVTGetRX7600RegistryID());
    if (flags & RNVTLowDelay) {
        CFDictionaryRef supported = NULL;
        CFStringRef key = kVTCompressionPropertyKey_MaxFrameDelayCount;
        OK(VTSessionCopySupportedPropertyDictionary(cm, &supported));
        CHECK(supported);
        if (CFDictionaryContainsKey(supported, key)) {
            CFTypeRef delay = NULL;
            OK(VTSessionCopyProperty(cm, key, NULL, &delay));
            CHECK(delay && CFEqual(delay, (__bridge CFNumberRef)@0));
            CFRelease(delay);
            printf("Verified MaxFrameDelayCount=0\n");
        }
        CFRelease(supported);
    }
    printf("PID %d, paired accelerator 0x%llx, flags 0x%x\n", getpid(), report.gpuRegistryID, report.flags);
    return cm;
}

static void reject(const Codec *codec, NSDictionary *spec, OSStatus expected) {
    NSDictionary *unchanged = [spec copy];
    VTCompressionSessionRef cm = NULL;
    RNVTSelection report = {1, 2, 3};
    OSStatus rc = RNVTCompressionSessionCreateWithInfo(NULL, width, height, codec->type,
        (__bridge CFDictionaryRef)spec, NULL, NULL, NULL, NULL, &cm, &report);
    CHECK(rc == expected && !cm && !report.gpuRegistryID && !report.flags && !report.reserved);
    CFStringRef name = NULL;
    CFDictionaryRef properties = NULL;
    rc = RNVTCopySupportedPropertyDictionaryForEncoder(width, height, codec->type,
        (__bridge CFDictionaryRef)spec, &name, &properties);
    CHECK(rc == expected && !name && !properties && [unchanged isEqual:spec]);
}

static void checkQuery(const Codec *codec, NSDictionary *spec) {
    CFStringRef name = NULL;
    CFDictionaryRef properties = NULL;
    OK(RNVTCopySupportedPropertyDictionaryForEncoder(width, height, codec->type,
                                                     (__bridge CFDictionaryRef)spec, &name, &properties));
    CHECK(name && CFEqual(name, codec->identifier) && properties);
    CHECK(CFDictionaryContainsKey(properties, kVTCompressionPropertyKey_RealTime));
    CHECK(CFDictionaryContainsKey(properties, kVTCompressionPropertyKey_AverageBitRate));
    CFRelease(properties);
    CFRelease(name);
    VTCompressionSessionRef session = NULL;
    OK(RNVTCompressionSessionCreate(NULL, width, height, codec->type, (__bridge CFDictionaryRef)spec,
                                    NULL, NULL, NULL, NULL, &session));
    CFTypeRef actual = NULL;
    OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, NULL, &actual));
    CHECK(actual && CFEqual(actual, codec->identifier));
    CFRelease(actual);
    checkBool(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, kCFBooleanTrue);
    VTCompressionSessionInvalidate(session);
    CFRelease(session);
    printf("PASS %s query and normal create agree\n", codec->name);
}

static NSDictionary *compatRequest(const Codec *codec, NSString *mode) {
    NSString *native = (__bridge NSString *)codec->identifier;
    NSString *apple = codec == &h264 ? (__bridge NSString *)GVA_H264_ID :
                                       @"com.apple.videotoolbox.videoencoder.hevc.gva";
    NSString *name = VT_SPEC(EncoderID), *gpu = VT_SPEC(RequiredEncoderGPURegistryID);
    NSString *low = VT_SPEC(EnableLowLatencyRateControl), *enable = VT_SPEC(EnableHardwareAcceleratedVideoEncoder);
    uint64_t rid = RNVTGetRX7600RegistryID();
    CHECK(rid);
    NSString *qualified = [NSString stringWithFormat:@"%@.%llx", apple, (unsigned long long)rid];
    if ([mode isEqual:@"invalid"]) {
        NSString *stale = [NSString stringWithFormat:@"%@.%llx", apple, (unsigned long long)(rid ^ 1)];
        reject(codec, @{name:stale}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{name:stale, gpu:@(rid), low:@YES}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{name:qualified, gpu:@(rid ^ 1)}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{name:[qualified stringByAppendingString:@".extra"]}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{name:[apple stringByAppendingString:@"."]}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{name:qualified, enable:@NO}, kVTParameterErr);
        reject(codec, @{gpu:@(rid ^ 1), name:native, low:@YES}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{gpu:@0}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{gpu:@(UINT64_MAX - 1)}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{gpu:@YES}, kVTParameterErr);
        reject(codec, @{gpu:@((double)rid)}, kVTParameterErr);
        reject(codec, @{gpu:@"123"}, kVTParameterErr);
        reject(codec, @{name:@123}, kVTParameterErr);
        reject(codec, @{low:@1}, kVTParameterErr);
        reject(codec, @{enable:@NO, name:native}, kVTParameterErr);
        reject(codec, @{enable:@NO, low:@YES}, kVTParameterErr);
        reject(codec, @{enable:@NO, gpu:@(rid)}, kVTParameterErr);
        reject(codec, @{gpu:@(rid), name:@"invalid.vendor.encoder"}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{low:@YES, name:@"invalid.vendor.encoder"}, kVTCouldNotFindVideoEncoderErr);
        const Codec *other = codec == &hevc ? &h264 : &hevc;
        reject(codec, @{name:(__bridge NSString *)other->identifier}, kVTCouldNotFindVideoEncoderErr);
        printf("PASS %s invalid requests rejected on create and query\n", codec->name);
        return nil;
    }
    if ([mode isEqual:@"disabled"]) {
        CHECK(getenv("RN_VT_NATIVE_DISABLE"));
        reject(codec, @{name:apple, gpu:@(rid), low:@YES}, kVTCouldNotFindVideoEncoderErr);
        reject(codec, @{name:qualified, gpu:@(rid), low:@YES}, kVTCouldNotFindVideoEncoderErr);
        printf("PASS %s disabled provider rejected\n", codec->name);
        return nil;
    }
    if ([mode isEqual:@"software"]) {
        VTCompressionSessionRef session = NULL;
        RNVTSelection report = {1, 2, 3};
        OK(RNVTCompressionSessionCreateWithInfo(NULL, width, height, codec->type,
            (__bridge CFDictionaryRef)@{enable:@NO}, NULL, NULL, NULL, NULL, &session, &report));
        CHECK(session && !report.flags && !report.gpuRegistryID && !report.reserved);
        // The software encoders on 25G429 do not expose the hardware flag.
        CFTypeRef chosen = NULL, hw = NULL;
        OK(VTSessionCopyProperty(session, kVTCompressionPropertyKey_EncoderID, NULL, &chosen));
        NSString *identifier = CFBridgingRelease(chosen);
        NSString *expected = codec == &h264 ? @"com.apple.videotoolbox.videoencoder.h264" :
                                             @"com.apple.videotoolbox.videoencoder.hevc.vcp";
        CHECK([identifier isEqualToString:expected]);
        OSStatus rc = VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                             NULL, &hw);
        CHECK((rc == kVTPropertyNotSupportedErr && !hw) || (!rc && hw == kCFBooleanFalse));
        if (hw) CFRelease(hw);
        VTCompressionSessionInvalidate(session);
        CFRelease(session);
        printf("PASS %s software only, %s\n", codec->name, identifier.UTF8String);
        return nil;
    }
    if ([mode isEqual:@"query"]) {
        checkQuery(codec, @{name:apple, gpu:@(rid), low:@YES});
        checkQuery(codec, @{name:qualified, gpu:@(rid), low:@YES});
        return nil;
    }
    if ([mode isEqual:@"concurrent"]) {
        dispatch_apply(2, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t i) {
            @autoreleasepool {
                const Codec *target = codecs[i];
                checkQuery(target, @{name:(__bridge NSString *)target->identifier, gpu:@(rid), low:@YES});
            }
        });
        return nil;
    }
    NSArray *parts = [mode componentsSeparatedByString:@"-"];
    NSMutableDictionary *spec = [requireHardware() mutableCopy];
    for (NSString *part in parts) {
        if ([part isEqual:@"rn"]) spec[name] = native;
        else if ([part isEqual:@"apple"]) spec[name] = apple;
        else if ([part isEqual:@"slot"]) spec[name] = qualified;
        else if ([part isEqual:@"gpu"]) spec[gpu] = @(rid);
        else if ([part isEqual:@"low"]) spec[low] = @YES;
        else if ([part isEqual:@"preferred"]) spec[VT_SPEC(PreferredEncoderGPURegistryID)] = @(rid);
        else if ([part isEqual:@"only"]) [spec removeObjectForKey:VT_SPEC(RequireHardwareAcceleratedVideoEncoder)];
        else CHECK([part isEqual:@"bgra"]);
    }
    return spec;
}
