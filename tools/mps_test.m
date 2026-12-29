// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// MPS on the RedNavi device: a Gaussian blur through MetalPerformanceShaders, as WindowServer does for desktop window effects. Same arguments as ci_test.
#import <Cocoa/Cocoa.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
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
        id<MTLCommandQueue> q = [dev newCommandQueue];
        printf("queue %p\n", q);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> a = [dev newTextureWithDescriptor:td];
        id<MTLTexture> b2 = [dev newTextureWithDescriptor:td];
        printf("textures %p %p\n", a, b2);
        MPSImageGaussianBlur *blur = [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:4.0f];
        printf("blur %p\n", blur);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        [blur encodeToCommandBuffer:cb sourceTexture:a destinationTexture:b2];
        [cb commit]; [cb waitUntilCompleted];
        printf("status %ld\n", (long)cb.status);
    }
    return 0;
}
