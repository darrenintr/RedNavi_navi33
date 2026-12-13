// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// Identical IOSurface workload for the offscreen harness and guarded CPU ICD.
#pragma once
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <IOSurface/IOSurface.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static inline BOOL rn_perf_device_ok(id<MTLDevice> device) {
    const char *expected = getenv("RN_PERF_EXPECT_DEVICE");
    if (!expected) return YES;
    if (![device.name containsString:@(expected)]) return NO;
    if (strcmp(expected, "SwiftShader")) return YES;
    const char *dir = getenv("RN_VK_DIR");
    NSString *icd = dir ? [@(dir) stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] : nil;
    return [icd.stringByResolvingSymlinksInPath.lastPathComponent isEqualToString:@"libvk_swiftshader.dylib"];
}

// The renderer signals after warmup. The pressure worker timestamps its
// start before replying, so the first measured frame is inside the window.
static inline BOOL rn_perf_barrier(uint64_t *pressureStart) {
    if (!getenv("RN_PERF_SYNC")) {
        if (pressureStart) *pressureStart = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        return YES;
    }
    struct pollfd p = {.fd = STDIN_FILENO, .events = POLLIN};
    char ready = 0;
    if (!pressureStart && write(p.fd, "1", 1) != 1) return NO;
    if (poll(&p, 1, 30000) != 1 || read(p.fd, &ready, 1) != 1 || ready != '1') return NO;
    if (!pressureStart) return YES;
    *pressureStart = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    return write(p.fd, "1", 1) == 1;
}

static id<MTLCommandBuffer> clearFrame(id<MTLCommandQueue> queue, id<MTLTexture> texture, MTLClearColor color) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = color;
    id<MTLCommandBuffer> frame = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [frame renderCommandEncoderWithDescriptor:pass];
    if (!render) return nil;
    [render endEncoding];
    return frame;
}

static inline int capturePressure(id<MTLDevice> device, void (^resetCounters)(void)) {
    if (!rn_perf_device_ok(device)) return 2;
    const char *profile = getenv("RN_CAPTURE_PRESSURE_PROFILE");
    if (!profile) profile = "legacy";
    enum { kMaxLive = 48 };
    static const unsigned mixed[][2] = {{640, 480}, {1920, 1080}, {1280, 720}, {3840, 2160},
        {800, 600}, {1913, 996}, {2560, 1440}, {1023, 767}, {1366, 768}};
    static const unsigned active[][2] = {{1920, 1080}, {1373, 797}, {2560, 1080}, {800, 600}};
    static const unsigned resize[][2] = {{3840, 2160}, {1913, 996}, {2560, 1440}, {641, 479}, {3440, 1440}};
    const unsigned (*sizes)[2] = NULL;
    unsigned sizeCount = 0, peak = 36, cycles = 200, stride = 10, rowAlignment = 64;
    if (!strcmp(profile, "mixed")) {
        sizes = mixed; sizeCount = sizeof(mixed) / sizeof(*mixed);
        peak = 40; cycles = 240; stride = 5; rowAlignment = 256;
    } else if (!strcmp(profile, "active")) {
        sizes = active; sizeCount = sizeof(active) / sizeof(*active);
        peak = 18; cycles = 180; stride = 1; rowAlignment = 128;
        const char *count = getenv("RN_PERF_PRESSURE_CYCLES");
        if (count && getenv("RN_PERF_SYNC")) {
            char *end = NULL;
            const unsigned long n = strtoul(count, &end, 10);
            if (!n || n > 10000 || *end) return 2;
            cycles = (unsigned)n;
        }
    } else if (!strcmp(profile, "resize")) {
        sizes = resize; sizeCount = sizeof(resize) / sizeof(*resize);
        peak = 3; cycles = 80; stride = 1; rowAlignment = 256;
    } else if (strcmp(profile, "legacy")) {
        fprintf(stderr, "Unknown capture pressure profile %s\n", profile);
        return 2;
    }
    id<MTLTexture> live[kMaxLive] = {nil};
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) return 1;
    unsigned failures = 0, checked = 0;
    // Turn the active ring twice (also a multiple of its four sizes) before
    // releasing the renderer. Keep the original preflight workloads unchanged.
    const unsigned warmup = sizes == active && getenv("RN_PERF_EXPECT_DEVICE") ? 2 * peak : 0;
    uint64_t start = 0;
    for (unsigned i = 0; i < warmup + cycles; i++) @autoreleasepool {
        if (i == warmup) {
            if (failures || checked != warmup) {
                fprintf(stderr, "pressure warmup: %u/%u checks, %u failures\n", checked, warmup, failures);
                return 1;
            }
            checked = 0;
            if (resetCounters) resetCounters();
            if (!rn_perf_barrier(&start)) return 2;
        }
        const unsigned slot = i % peak;
        const size_t width = sizes ? sizes[i % sizeCount][0] : i % 2 ? 1913 : 1920;
        const size_t height = sizes ? sizes[i % sizeCount][1] : i % 2 ? 996 : 1080;
        const size_t pitch = (width * 4 + rowAlignment - 1) & ~(size_t)(rowAlignment - 1);
        live[slot] = nil;
        NSDictionary *properties = @{(__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
            (__bridge NSString *)kIOSurfacePixelFormat: @0x42475241u};
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        if (!surface) { failures++; continue; }
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                      width:width height:height mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        live[slot] = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        if (!live[slot]) {
            if (++failures <= 6) printf("IOSurface texture allocation %u failed\n", i);
        } else if (i % stride == 0) {
            const unsigned marker = i / stride;
            const BOOL red = (marker & 1) == 0, green = (marker & 2) != 0;
            id<MTLCommandBuffer> commands = clearFrame(queue, live[slot], MTLClearColorMake(red, green, !red, 1));
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.status != MTLCommandBufferStatusCompleted || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) failures++;
            else {
                const uint8_t *base = IOSurfaceGetBaseAddress(surface);
                const uint32_t want = 0xff000000u | (red ? 0xff0000u : 0xffu) | (green ? 0xff00u : 0);
                const size_t coords[][2] = {{0, 0}, {width - 1, 0}, {width / 2, height / 2}, {0, height - 1}, {width - 1, height - 1}};
                BOOL correct = base != NULL;
                for (unsigned j = 0; correct && j < sizeof(coords) / sizeof(*coords); j++) {
                    const uint32_t *pixel = (const uint32_t *)(base + coords[j][1] * pitch + coords[j][0] * 4);
                    correct = *pixel == want;
                }
                checked++;
                if (!correct) failures++;
                if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL)) failures++;
            }
        }
        CFRelease(surface);
    }
    const unsigned planned = (cycles + stride - 1) / stride;
    if (getenv("RN_PERF_EXPECT_DEVICE"))
        fprintf(stderr, "rn_capture_pressure pid=%d start_ns=%llu end_ns=%llu profile=%s warmup=%u cycles=%u checked=%u failures=%u\n",
                getpid(), start, clock_gettime_nsec_np(CLOCK_MONOTONIC), profile, warmup, cycles, checked, failures);
    printf("IOSurface capture pressure [%s]: %u cycles, up to %u live, %u of %u output checks, %u failures\n",
        profile, cycles, peak, checked, planned, failures);
    return failures || checked != planned;
}
