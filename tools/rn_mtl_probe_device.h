// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
#pragma once

#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>

// After loading a bundle, distinguish a missing accelerator from an init
// failure. The small command-line probes report different exit codes for them.
static inline BOOL rn_probe_loaded_device(id<MTLDevice> *out) {
    Class deviceClass = objc_getClass("RedNaviMTLDevice");
    io_service_t service = IO_OBJECT_NULL;
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (deviceClass && IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane, kIORegistryIterateRecursively, &iterator) == KERN_SUCCESS) {
        io_object_t object;
        while (!service && (object = IOIteratorNext(iterator))) {
            if (IOObjectConformsTo(object, "IOAccelerator")) service = object;
            else IOObjectRelease(object);
        }
        IOObjectRelease(iterator);
    }
    if (!deviceClass || !service) return NO;
    id allocated = ((id (*)(id, SEL))objc_msgSend)((id)deviceClass, sel_registerName("alloc"));
    *out = ((id (*)(id, SEL, unsigned))objc_msgSend)(allocated, sel_registerName("initWithAcceleratorPort:"), service);
    return YES;
}

static inline id<MTLDevice> rn_probe_device_from_bundle(const char *path) {
    if (!path || !strcmp(path, "system")) return MTLCreateSystemDefaultDevice();
    NSBundle *bundle = [NSBundle bundleWithPath:@(path)];
    NSError *error = nil;
    if (![bundle loadAndReturnError:&error]) {
        fprintf(stderr, "cannot load %s: %s\n", path, error.localizedDescription.UTF8String ?: "unknown error");
        return nil;
    }
    id<MTLDevice> device = nil;
    if (!rn_probe_loaded_device(&device)) fprintf(stderr, "no RedNaviMTLDevice class or accelerator service\n");
    return device;
}

static inline int rn_probe_device_arg(int argc, char **argv, id<MTLDevice> *device) {
    const char *path = argc > 1 ? argv[1] : NULL;
    if (!path || !strcmp(path, "system")) {
        *device = MTLCreateSystemDefaultDevice();
    } else {
        if (![[NSBundle bundleWithPath:@(path)] load]) { puts("bundle load failed"); return 3; }
        if (!rn_probe_loaded_device(device)) { puts("no RedNaviMTLDevice or accelerator"); return 3; }
    }
    if (!*device) { puts("no device"); return 4; }
    return 0;
}
