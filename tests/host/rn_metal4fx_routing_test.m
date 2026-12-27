// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Exercise the real descriptor routing without asking Apple about a fake GPU.
#import "RNFXRouting.h"
#import "RNFSR314Internal.h"
#import <objc/runtime.h>
#include <assert.h>
#include <unistd.h>

static unsigned created, forwarded;
RNTemporalScaler *RNFXCreate314(id<MTLDevice> device, MTLFXTemporalScalerDescriptor *desc) {
    assert(device && desc);
    ++created;
    return nil;
}
RNFrameInterpolator *RNFXCreateInterpolation(id<MTLDevice> device, MTLFXFrameInterpolatorDescriptor *desc) {
    (void)device; (void)desc;
    abort(); // The scale-only factory must never create an interpolator.
}

@interface FXRouteDevice : NSObject
@end
@implementation FXRouteDevice
@end

static BOOL previousTemporal(id cls, SEL sel, id device) {
    assert(cls && sel && device);
    ++forwarded;
    return NO;
}
static BOOL previousInterpolation(id cls, SEL sel, id device) {
    assert(cls && sel && device);
    ++forwarded;
    return YES;
}
static id previousFactory(id desc, SEL sel, id device) __attribute__((ns_returns_retained));
static id previousFactory(id desc, SEL sel, id device) {
    assert(desc && sel && device);
    ++forwarded;
    return nil;
}

int main(void) {
    @autoreleasepool {
        unsetenv("RN_METALFX_FSR314");
        unsetenv("RN_METALFX_EXECUTABLE");
        assert(!RNFXRequestedRoutes());
        setenv("RN_METALFX_FSR314", "generate", 1);
        assert(!RNFXRequestedRoutes());
        setenv("RN_METALFX_EXECUTABLE", "/bin/sh", 1);
        assert(!RNFXRequestedRoutes());
        setenv("RN_METALFX_EXECUTABLE", NSBundle.mainBundle.executablePath.fileSystemRepresentation, 1);
        assert(RNFXRequestedRoutes() == (geteuid() ? RNFXStandard | RNFXMetal4 | RNFXInterpolation : 0));
        setenv("RN_METALFX_FSR314", "invalid", 1);
        assert(!RNFXRequestedRoutes());
        setenv("RN_METALFX_FSR314", "scale", 1);
        assert(RNFXRequestedRoutes() == (geteuid() ? RNFXStandard | RNFXMetal4 : 0));

        Class t = MTLFXTemporalScalerDescriptor.class, f = MTLFXFrameInterpolatorDescriptor.class;
        Class child = objc_allocateClassPair(f, "FXRouteChild", 0);
        assert(child);
        objc_registerClassPair(child);
        method_setImplementation(class_getClassMethod(t, @selector(supportsDevice:)), (IMP)previousTemporal);
        method_setImplementation(class_getClassMethod(t, @selector(supportsMetal4FX:)), (IMP)previousTemporal);
        method_setImplementation(class_getClassMethod(f, @selector(supportsDevice:)), (IMP)previousInterpolation);
        method_setImplementation(class_getInstanceMethod(t, @selector(newTemporalScalerWithDevice:)), (IMP)previousFactory);
        id<MTLDevice> selected = (id)[FXRouteDevice new], other = (id)[FXRouteDevice new];
        RNFXAcceptDevice accepts = ^BOOL(id<MTLDevice> d){ return d == selected; };
        assert(!RNFXInstallRoutes(FXRouteDevice.class, 0, accepts));
        assert(RNFXInstallRoutes(FXRouteDevice.class, RNFXStandard, accepts));
        assert([t supportsDevice:selected]);
        assert(![f supportsDevice:selected] && ![child supportsDevice:selected]);
        assert(![[MTLFXFrameInterpolatorDescriptor new] newFrameInterpolatorWithDevice:selected]);
        MTLFXTemporalScalerDescriptor *d = [MTLFXTemporalScalerDescriptor new];
        assert(![d newTemporalScalerWithDevice:selected]);
        assert(created == 1 && !forwarded);
        assert(![t supportsMetal4FX:selected]);
        assert(![t supportsDevice:other] && [child supportsDevice:other]);
        assert(![d newTemporalScalerWithDevice:other]);
        assert(created == 1 && forwarded == 4);
        puts("MetalFX executable selection, scale-only mode and original factory forwarding passed (no GPU)");
    }
}
