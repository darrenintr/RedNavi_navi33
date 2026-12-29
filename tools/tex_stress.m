// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Many small textures on the RedNavi device until one is refused (WindowServer lost them after ~150): prints how many, and how many at each step. Same arguments as ci_test.
#import <Cocoa/Cocoa.h>
#import "rn_mtl_probe_device.h"
#include "rn_probe_crash.h"

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        rn_probe_install_crash_handler();
        id<MTLDevice> dev = nil;
        int rc = rn_probe_device_arg(argc, argv, &dev);
        if (rc) return rc;
        printf("device %s (%s)\n", dev.name.UTF8String, class_getName(object_getClass(dev)));
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:80 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        int n = argc > 2 ? atoi(argv[2]) : 2000;
        NSMutableArray *keep = [NSMutableArray new];
        int fail = 0;
        for (int i = 0; i < n; i++) {
            id<MTLTexture> t = [dev newTextureWithDescriptor:td];
            if (!t) { if (!fail) printf("first failure at texture %d\n", i); fail++; continue; }
            [keep addObject:t];
        }
        printf("made %lu of %d, %d failed\n", (unsigned long)keep.count, n, fail);
        [keep removeAllObjects];
        int ok2 = 0;
        for (int i = 0; i < 200; i++) { id<MTLTexture> t = [dev newTextureWithDescriptor:td]; if (t) ok2++; }
        printf("after freeing all: %d of 200 made\n", ok2);
    }
    return 0;
}
