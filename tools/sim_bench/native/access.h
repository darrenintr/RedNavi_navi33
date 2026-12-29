// SPDX-License-Identifier: BSD-3-Clause
// Development-only CoreSimulator interfaces shared by the input and LCD probes.
#pragma once
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <dlfcn.h>

enum { Width = 1170, Height = 2532 };
static NSString *const developer = @SIM_DEVELOPER_DIR;
static NSString *const model = @"com.apple.CoreSimulator.SimDeviceType.iPhone-16e";

@interface NSObject(SimBenchRead)
+ (id)sharedServiceContextForDeveloperDir:(NSString *)path error:(NSError **)err;
- (id)defaultDeviceSetWithError:(NSError **)err;
- (NSDictionary *)devicesByUDID;
- (NSUUID *)UDID;
- (NSString *)stateString;
- (NSString *)deviceTypeIdentifier;
- (id)io;
- (id)ioPorts;
- (id)descriptor;
- (CGSize)displaySize;
- (id)framebufferSurface;
- (void)registerCallbackWithUUID:(NSUUID *)uuid damageRectanglesCallback:(void (^)(NSArray *))callback;
- (void)unregisterDamageRectanglesCallbackWithUUID:(NSUUID *)uuid;
@end

static NSUUID *requestedDevice(const char *arg) {
    NSString *value = [NSString stringWithUTF8String:arg];
    if (value.length != 36) return nil;
    NSUUID *key = [[NSUUID alloc] initWithUUIDString:value];
    return [key.UUIDString isEqualToString:value.uppercaseString] ? key : nil;
}

// --check stops before requesting a service context or consulting a device.
static BOOL loadCore(void) {
    if (!dlopen("/Library/Developer/PrivateFrameworks/CoreSimulator.framework/CoreSimulator",
                RTLD_NOW | RTLD_LOCAL)) {
        fprintf(stderr, "CoreSimulator unavailable: %s\n", dlerror());
        return NO;
    }
    Class context = objc_lookUpClass("SimServiceContext");
    Class device = objc_lookUpClass("SimDevice");
    BOOL supported =
        [context respondsToSelector:@selector(sharedServiceContextForDeveloperDir:error:)] &&
        [context instancesRespondToSelector:@selector(defaultDeviceSetWithError:)] &&
        [objc_lookUpClass("SimDeviceSet") instancesRespondToSelector:@selector(devicesByUDID)] &&
        [device instancesRespondToSelector:@selector(UDID)] &&
        [device instancesRespondToSelector:@selector(stateString)] &&
        [device instancesRespondToSelector:@selector(deviceTypeIdentifier)] &&
        [device instancesRespondToSelector:@selector(io)] &&
        objc_getProtocol("SimDisplayIOSurfaceRenderable");
    if (!supported) fprintf(stderr, "Unsupported CoreSimulator API\n");
    return supported;
}

static BOOL targetMatches(id device, NSUUID *key) {
    return key && [[device UDID] isEqual:key] &&
           [[device deviceTypeIdentifier] isEqualToString:model] &&
           [[device stateString] isEqualToString:@"Booted"];
}

static BOOL matchesLCD(id surface) {
    if (!surface || CFGetTypeID((__bridge CFTypeRef)surface) != IOSurfaceGetTypeID()) return NO;
    IOSurfaceRef ref = (__bridge IOSurfaceRef)surface;
    return IOSurfaceGetWidth(ref) == Width && IOSurfaceGetHeight(ref) == Height;
}

// Both callers must validate the exact UDID, device type and framebuffer.
// A missing, ambiguous or stale display is a hard error before opening HID.
static id booted16e(NSUUID *key, id *lcd) {
    if (!key) return nil;
    NSError *error = nil;
    id ctx = [NSClassFromString(@"SimServiceContext") sharedServiceContextForDeveloperDir:developer error:&error];
    id set = [ctx defaultDeviceSetWithError:&error];
    id device = [set devicesByUDID][key];
    if (!targetMatches(device, key)) {
        fprintf(stderr, "A booted iPhone 16e with the requested UDID is required.\n");
        return nil;
    }
    id matched = nil;
    for (id port in [[device io] ioPorts]) {
        id desc = [port descriptor];
        if (![desc conformsToProtocol:objc_getProtocol("SimDisplayIOSurfaceRenderable")] ||
            ![desc respondsToSelector:@selector(displaySize)] ||
            ![desc respondsToSelector:@selector(framebufferSurface)]) continue;
        CGSize size = [desc displaySize];
        if (size.width != Width || size.height != Height) continue;
        if (matched) {
            fprintf(stderr, "Ambiguous simulator LCD\n");
            return nil;
        }
        matched = desc;
    }
    if (!matchesLCD([matched framebufferSurface]) || !targetMatches(device, key)) {
        fprintf(stderr, "Active 1170x2532 simulator LCD required\n");
        return nil;
    }
    if (lcd) *lcd = matched;
    return device;
}
