// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#import "RNFXRouting.h"
#import "RNFSR314Internal.h"
#import <objc/runtime.h>
#include <mach-o/dyld.h>
#include <sys/stat.h>

RNFXRoutes RNFXRequestedRoutes(void) {
    const char *mode = getenv("RN_METALFX_FSR314"), *target = getenv("RN_METALFX_EXECUTABLE");
    if (!mode || (strcmp(mode,"scale") && strcmp(mode,"generate")) || !target || *target != '/') return 0;
    char path[PATH_MAX];
    uint32_t size = sizeof(path);
    struct stat actual, expected;
    if (_NSGetExecutablePath(path, &size) || stat(path, &actual) || stat(target, &expected) ||
        actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino ||
        !S_ISREG(actual.st_mode) || geteuid() == 0) return 0;
    return RNFXStandard | RNFXMetal4 | (!strcmp(mode,"generate") ? RNFXInterpolation : 0);
}

typedef BOOL (*Support)(id, SEL, id);
typedef id __attribute__((ns_returns_retained)) (*Factory)(id, SEL, id);
typedef id __attribute__((ns_returns_retained)) (*Factory4)(id, SEL, id, id);
typedef struct { Support check, check4; Factory make; Factory4 make4; } Methods;
static Methods temporal, interpolation;
static RNFXRoutes enabled;
static Class deviceClass;
static RNFXAcceptDevice admitted;

@interface RNTemporalScaler (Auto)
- (void)rnEnableAutomaticCamera;
@end

static BOOL matches(id device, RNFXRoutes api) {
    return (enabled & api) && object_getClass(device) == deviceClass && admitted(device);
}
static BOOL supports(id cls, SEL sel, id device) {
    const BOOL fi = [cls isSubclassOfClass:MTLFXFrameInterpolatorDescriptor.class];
    const BOOL four = sel == @selector(supportsMetal4FX:);
    Methods methods = fi ? interpolation : temporal;
    if (matches(device, four ? RNFXMetal4 : RNFXStandard)) return !fi || (enabled & RNFXInterpolation);
    return (four ? methods.check4 : methods.check)(cls, sel, device);
}
static id create(id desc, id device, BOOL fi) {
    if (fi) return (enabled & RNFXInterpolation) ? RNFXCreateInterpolation(device, desc) : nil;
    RNTemporalScaler *scaler = RNFXCreate314(device, desc);
    [scaler rnEnableAutomaticCamera];
    return scaler;
}
static id make(id desc, SEL sel, id device) __attribute__((ns_returns_retained));
static id make(id desc, SEL sel, id device) {
    BOOL fi = sel == @selector(newFrameInterpolatorWithDevice:);
    if (matches(device, RNFXStandard)) return create(desc, device, fi);
    return (fi ? interpolation : temporal).make(desc, sel, device);
}
static id make4(id desc, SEL sel, id device, id compiler) __attribute__((ns_returns_retained));
static id make4(id desc, SEL sel, id device, id compiler) {
    BOOL fi = sel == @selector(newFrameInterpolatorWithDevice:compiler:);
    if (matches(device, RNFXMetal4)) {
        if (compiler && [compiler device] != device) return nil;
        return create(desc, device, fi);
    }
    return (fi ? interpolation : temporal).make4(desc, sel, device, compiler);
}

BOOL RNFXInstallRoutes(Class cls, RNFXRoutes routes, RNFXAcceptDevice accepts) {
    if (!cls || !accepts || !(routes & (RNFXStandard | RNFXMetal4))) return NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Class t = MTLFXTemporalScalerDescriptor.class, f = MTLFXFrameInterpolatorDescriptor.class;
        Method methods[] = {
            class_getClassMethod(t, @selector(supportsDevice:)), class_getClassMethod(t, @selector(supportsMetal4FX:)),
            class_getInstanceMethod(t, @selector(newTemporalScalerWithDevice:)),
            class_getInstanceMethod(t, @selector(newTemporalScalerWithDevice:compiler:)),
            class_getClassMethod(f, @selector(supportsDevice:)), class_getClassMethod(f, @selector(supportsMetal4FX:)),
            class_getInstanceMethod(f, @selector(newFrameInterpolatorWithDevice:)),
            class_getInstanceMethod(f, @selector(newFrameInterpolatorWithDevice:compiler:))
        };
        for (unsigned i = 0; i < 8; ++i) if (!methods[i]) return;
        // Populate all originals before publishing the first replacement.
        for (unsigned i = 0; i < 8; i += 4) {
            Methods *m = i ? &interpolation : &temporal;
            m->check = (Support)method_getImplementation(methods[i]);
            m->check4 = (Support)method_getImplementation(methods[i+1]);
            m->make = (Factory)method_getImplementation(methods[i+2]);
            m->make4 = (Factory4)method_getImplementation(methods[i+3]);
        }
        deviceClass = cls;
        admitted = [accepts copy];
        enabled = routes;
        class_addProtocol(RNTemporalScaler.class, @protocol(MTLFXTemporalScaler));
        class_addProtocol(RNFrameInterpolator.class, @protocol(MTLFXFrameInterpolator));
        for (unsigned i = 0; i < 8; i += 4) {
            if (routes & RNFXStandard) {
                method_setImplementation(methods[i+2], (IMP)make);
                method_setImplementation(methods[i], (IMP)supports);
            }
            if (routes & RNFXMetal4) {
                method_setImplementation(methods[i+3], (IMP)make4);
                method_setImplementation(methods[i+1], (IMP)supports);
            }
        }
    });
    return cls == deviceClass && routes == enabled;
}
