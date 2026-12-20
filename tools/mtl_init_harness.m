// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// Runs what Metal does for one accelerator in a single process, without registering anything: loads the plug-in bundle, finds the accelerator in the registry (also an
// unregistered one), and sends the plug-in class -initWithAcceleratorPort:. A SIGSEGV handler prints the fault address, the registers and the regions around it, so a
// crash of the framework's user-space code shows where it reads (docs/M6_ACCELERATOR_STUDY.md, section 9).
// usage: mtl_init_harness [bundle]   (default /Library/GPUBundles/RedNaviMTLDriver.bundle)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <IOSurface/IOSurface.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <dlfcn.h>
#include "../mesa-bridge/test/vk_dispatch_spv.h"
#include "../mesa-bridge/test/vk_copy2_spv.h"
#include "../tests/host/metal_hazard_graph.h"
#include "rn_mtl_perf.h"
#include <signal.h>
#include <execinfo.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <errno.h>
#include <mach/vm_region.h>
#include <sys/ucontext.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>

int rn_mtl_color_planes(id<MTLDevice> device, const char *clip);
int rn_mtl_atlas_bench(id<MTLDevice> device);
int rn_mtl_nocopy_bench(id<MTLDevice> device);
int rn_mtl_residency_bench(id<MTLDevice> device);

static void handler(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    _STRUCT_X86_THREAD_STATE64 *s = &uc->uc_mcontext->__ss;
    char b[2048];
    int n = snprintf(b, sizeof(b), "\nSIGNAL %d at address %p\nrip %llx rsp %llx rbp %llx\nrax %llx rbx %llx rcx %llx rdx %llx\nrsi %llx rdi %llx r8 %llx r9 %llx\nr10 %llx r11 %llx r12 %llx r13 %llx r14 %llx r15 %llx\n",
                     sig, si->si_addr, s->__rip, s->__rsp, s->__rbp, s->__rax, s->__rbx, s->__rcx, s->__rdx, s->__rsi, s->__rdi, s->__r8, s->__r9, s->__r10, s->__r11, s->__r12, s->__r13, s->__r14, s->__r15);
    write(2, b, n);
    { void *bt[40]; int nb = backtrace(bt, 40); backtrace_symbols_fd(bt, nb, 2); }
    // regions near the fault address
    mach_vm_address_t a = (mach_vm_address_t)si->si_addr > 0x40000 ? (mach_vm_address_t)si->si_addr - 0x40000 : 0;
    for (int i = 0; i < 12; i++) {
        mach_vm_size_t sz = 0; vm_region_basic_info_data_64_t info; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj;
        if (mach_vm_region(mach_task_self(), &a, &sz, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &cnt, &obj) != KERN_SUCCESS) break;
        n = snprintf(b, sizeof(b), "region %llx-%llx prot %d/%d share %d\n", a, a + sz, info.protection, info.max_protection, info.shared);
        write(2, b, n);
        a += sz;
        if (a > (mach_vm_address_t)si->si_addr + 0x10000) break;
    }
    _exit(139);
}

static int framesInFlightTest(id<MTLDevice> device) {
    const char *asyncFrames = getenv("RN_MTL_ASYNC_FRAMES");
    if (asyncFrames && !strcmp(asyncFrames, "0")) return 1;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:1920 height:1080 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> targets[] = {[device newTextureWithDescriptor:desc], [device newTextureWithDescriptor:desc]};
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue || !targets[0] || !targets[1]) return 2;
    dispatch_semaphore_t started = dispatch_semaphore_create(0), release = dispatch_semaphore_create(0);
    id<MTLCommandBuffer> red = clearFrame(queue, targets[0], MTLClearColorMake(1, 0, 0, 1));
    if (!red) return 3;
    [red addScheduledHandler:^(id<MTLCommandBuffer> command) {
        dispatch_semaphore_signal(started);
        dispatch_semaphore_wait(release, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
    }];
    NSMutableArray *completionOrder = [NSMutableArray array];
    [red addCompletedHandler:^(id<MTLCommandBuffer> command) { [completionOrder addObject:@0]; }];
    [red commit];
    if (dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC))) return 4;
    id<MTLCommandBuffer> blue = clearFrame(queue, targets[1], MTLClearColorMake(0, 0, 1, 1));
    [blue addCompletedHandler:^(id<MTLCommandBuffer> command) { [completionOrder addObject:@1]; }];
    [blue commit];
    // The blocked scheduled callback must not stall later GPU submission.
    [blue waitUntilScheduled];
    const BOOL queued = blue.status >= MTLCommandBufferStatusScheduled && blue.status != MTLCommandBufferStatusError;
    dispatch_semaphore_signal(release);
    [blue waitUntilCompleted];
    [red waitUntilCompleted];
    if (!queued || red.status != MTLCommandBufferStatusCompleted || blue.status != MTLCommandBufferStatusCompleted ||
        ![completionOrder isEqualToArray:@[@0, @1]]) return 5;
    for (unsigned slot = 0; slot < 2; slot++) {
        uint32_t pixel = 0;
        [targets[slot] getBytes:&pixel bytesPerRow:4 fromRegion:MTLRegionMake2D(1919, 1079, 1, 1) mipmapLevel:0];
        if (pixel != (slot ? 0xff0000ff : 0xffff0000)) return 6;
    }
    enum { kFrames = 48 };
    id<MTLCommandBuffer> pending[2] = {nil};
    uint32_t expected[2] = {0};
    const MTLRegion corner = MTLRegionMake2D(1919, 1079, 1, 1);
    for (unsigned i = 0; i < kFrames + 2; i++) @autoreleasepool {
        const unsigned slot = i % 2;
        if (pending[slot]) {
            [pending[slot] waitUntilCompleted];
            uint32_t pixel = 0;
            [targets[slot] getBytes:&pixel bytesPerRow:4 fromRegion:corner mipmapLevel:0];
            if (pending[slot].status != MTLCommandBufferStatusCompleted || pixel != expected[slot]) return 7;
        }
        if (i >= kFrames) continue;
        const unsigned green = (i / 2) % 4;
        pending[slot] = clearFrame(queue, targets[slot], MTLClearColorMake(slot == 0, green / 3.0, slot == 1, 1));
        if (!pending[slot]) return 8;
        expected[slot] = 0xff000000u | (slot ? 0xffu : 0xff0000u) | (green * 85u << 8);
        [pending[slot] commit];
    }
    desc.width = 16;
    desc.height = 16;
    id<MTLTexture> splitTarget = [device newTextureWithDescriptor:desc];
    id<MTLCommandBuffer> split = [queue commandBuffer];
    if (!splitTarget || !split) return 9;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = splitTarget;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    for (unsigned i = 0; i < 65; i++) {
        pass.colorAttachments[0].clearColor = i == 64 ? MTLClearColorMake(1, 0, 1, 1) : MTLClearColorMake(0, 1, 0, 1);
        id<MTLRenderCommandEncoder> encoder = [split renderCommandEncoderWithDescriptor:pass];
        if (!encoder) return 10;
        [encoder endEncoding];
    }
    [split commit];
    [split waitUntilCompleted];
    uint32_t lastPixel = 0;
    [splitTarget getBytes:&lastPixel bytesPerRow:4 fromRegion:MTLRegionMake2D(15, 15, 1, 1) mipmapLevel:0];
    if (split.status != MTLCommandBufferStatusCompleted || lastPixel != 0xffff00ff) return 11;
    puts("Two 1080p frames queued before completion, 48 changing frames through a two-slot ring, and 65 passes in one command buffer");
    return 0;
}

// Read through a shader so the surface takes the compositor's normal
// sampled-texture import path, including eligibility for read-only DMA.
static BOOL importCorner(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipeline,
                         id<MTLTexture> source, id<MTLBuffer> result, uint32_t *seen) {
    id<MTLCommandBuffer> frame = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [frame computeCommandEncoder];
    if (!encoder) return NO;
    [encoder setComputePipelineState:pipeline];
    [encoder setTexture:source atIndex:0];
    [encoder setBuffer:result offset:0 atIndex:0];
    [encoder dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];
    [frame commit];
    [frame waitUntilCompleted];
    if (frame.status != MTLCommandBufferStatusCompleted) return NO;
    *seen = *(const uint32_t *)result.contents;
    return YES;
}

static int textureReuseTest(id<MTLDevice> device) {
    const BOOL aligned = getenv("RN_MTL_IOSURFACE_HOST_IMPORT_TEST") != NULL;
    const NSUInteger width = 1920, height = 24, pitch = width * 4 + (aligned ? 256 : 64);
    NSMutableDictionary *properties = [@{(__bridge NSString *)kIOSurfaceWidth: @(width), (__bridge NSString *)kIOSurfaceHeight: @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfaceBytesPerRow: @(pitch),
        (__bridge NSString *)kIOSurfacePixelFormat: @0x42475241u} mutableCopy];
    if (aligned) properties[(__bridge NSString *)kIOSurfaceAllocSize] = @((pitch * height + 4095) & ~(NSUInteger)4095);
    __attribute__((objc_precise_lifetime)) id keepSurface = CFBridgingRelease(IOSurfaceCreate((__bridge CFDictionaryRef)properties));
    IOSurfaceRef surface = (__bridge IOSurfaceRef)keepSurface;
    if (!surface) return 1;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:width height:height mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> source = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLBuffer> result = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
    if (!source || !queue || !result) return 2;
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void strip_corner(texture2d<float> src [[texture(0)]], device uint *out [[buffer(0)]]) {"
         "  uint4 p = uint4(round(src.read(uint2(src.get_width()-1, src.get_height()-1)) * 255.0));"
         "  *out = p.b | (p.g << 8) | (p.r << 16) | (p.a << 24);"
         "}" options:nil error:&error];
    id<MTLFunction> function = [library newFunctionWithName:@"strip_corner"];
    id<MTLComputePipelineState> pipeline = function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
    if (!pipeline) {
        fprintf(stderr, "Menu strip pipeline: %s\n", error.localizedDescription.UTF8String ?: "missing function");
        return 2;
    }
    const uint32_t seed = IOSurfaceGetSeed(surface);
    uint32_t *endPixel = (uint32_t *)((uint8_t *)IOSurfaceGetBaseAddress(surface) + (height - 1) * pitch + (width - 1) * 4);
    // Warm the cached seed before changing a menu-sized surface in place.
    // Every seed-stable update must reach the very next command buffer.
    for (unsigned run = 0; run < 16; run++) {
        const uint32_t written = run < 12 ? 0xff112233 : 0xff446677 + run;
        *endPixel = written;
        uint32_t seen = 0;
        if (!importCorner(queue, pipeline, source, result, &seen)) return 3;
        if (IOSurfaceGetSeed(surface) != seed || seen != written) {
            fprintf(stderr, "Menu strip import %u: expected %08x at seed %u, saw %08x at seed %u\n",
                    run, written, seed, seen, IOSurfaceGetSeed(surface));
            return 3;
        }
    }
    // Round-trip through Vulkan with a load/store pass. The first pass
    // establishes the GPU baseline, then a seed-stable write changes one row.
    uint32_t *firstPixel = IOSurfaceGetBaseAddress(surface);
    *firstPixel = 0xff007733;
    for (unsigned run = 0; run < 2; run++) {
        const uint32_t value = run ? 0xff13579b : 0xff446677;
        *endPixel = value;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = source;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> frame = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [frame renderCommandEncoderWithDescriptor:pass];
        if (!enc) return 6;
        [enc endEncoding];
        [frame commit];
        [frame waitUntilCompleted];
        if (frame.status != MTLCommandBufferStatusCompleted || *firstPixel != 0xff007733 || *endPixel != value) return 7;
    }
    id<MTLBuffer> shared = [device newBufferWithLength:pitch * height options:MTLResourceStorageModeShared];
    id<MTLTexture> backed = [shared newTextureWithDescriptor:desc offset:0 bytesPerRow:pitch];
    if (!shared.contents || !backed) return 4;
    const MTLRegion corner = MTLRegionMake2D(width - 1, height - 1, 1, 1);
    uint32_t *backedPixel = (uint32_t *)((uint8_t *)shared.contents + (height - 1) * pitch + (width - 1) * 4);
    for (unsigned i = 0; i < 4; i++) {
        const uint32_t value = i < 2 ? 0xff007733 : 0xff000044;
        *backedPixel = value;
        uint32_t seen = 0;
        [backed getBytes:&seen bytesPerRow:4 fromRegion:corner mipmapLevel:0];
        if (seen != value) return 5;
    }
    puts("IOSurface GPU round-trip and buffer-backed assets preserved padded rows and detected seed-stable writes");
    return 0;
}

// The pipeline trace of the plug-in (RN_PROFILE_PIPELINE=1) is written to this process's stderr; the test counts
// the upload_encode events of the texture through a pipe on stderr.
static char clientErrBuf[1 << 20];
static size_t clientErrLen;
static int clientErrPipe[2] = {-1, -1};
static int clientErrSaved = -1;

static void clientCaptureStderr(void) {
    if (clientErrPipe[0] >= 0 || pipe(clientErrPipe)) return;
    clientErrSaved = dup(STDERR_FILENO);
    dup2(clientErrPipe[1], STDERR_FILENO);
    fcntl(clientErrPipe[0], F_SETFL, O_NONBLOCK);
}

static void clientRestoreStderr(void) {
    if (clientErrPipe[0] < 0) return;
    dup2(clientErrSaved, STDERR_FILENO);
    close(clientErrSaved);
    close(clientErrPipe[0]);
    close(clientErrPipe[1]);
    clientErrPipe[0] = clientErrPipe[1] = clientErrSaved = -1;
}

// Command buffers of the test upload only the client-memory texture: the destination is written by the GPU and
// read back through getBytes, and a read-back is a readback_encode event, not an upload_encode one.
static unsigned clientUploadCount(void) {
    if (clientErrPipe[0] >= 0) {
        char tmp[65536];
        ssize_t n;
        while ((n = read(clientErrPipe[0], tmp, sizeof(tmp))) > 0) {
            if (clientErrLen + (size_t)n >= sizeof(clientErrBuf)) { clientErrLen = 0; continue; }
            memcpy(clientErrBuf + clientErrLen, tmp, (size_t)n);
            clientErrLen += (size_t)n;
        }
    }
    const char *needle = "stage=upload_encode path=texture";
    const size_t nl = strlen(needle);
    unsigned count = 0;
    for (size_t i = 0; i + nl <= clientErrLen; i++)
        if (!memcmp(clientErrBuf + i, needle, nl)) count++;
    return count;
}

// One command buffer that copies the client texture into the destination and reads the destination back.
static MTLCommandBufferStatus clientRunCb(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pso,
                                        id<MTLTexture> tex, id<MTLTexture> dst, NSUInteger w, NSUInteger h,
                                        NSUInteger bpr, uint8_t *out) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setTexture:tex atIndex:0];
    [enc setTexture:dst atIndex:1];
    [enc dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
    [enc endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    [dst getBytes:out bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    return cb.status;
}

static int clientTextureTest(id<MTLDevice> device) {
    // RN_CLIENT_TEXTURE_TEST: a texture over the caller's memory (the newTiledTextureWithBytesNoCopy:... entry point
    // of CoreAnimation) is uploaded on the first command buffer that samples it and again only when its rows
    // changed. The pixels are checked through a kernel that copies the texture into a second texture.
    setenv("RN_PROFILE_PIPELINE", "1", 0);
    id<MTLDevice> d = device;
    NSString *source = @"#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "kernel void client_copy(texture2d<float, access::read> src [[texture(0)]],\n"
        "                        texture2d<float, access::write> dst [[texture(1)]],\n"
        "                        uint2 gid [[thread_position_in_grid]]) {\n"
        "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
        "    dst.write(src.read(gid), gid);\n"
        "}\n";
    NSError *e = nil;
    id<MTLLibrary> lib = [d newLibraryWithSource:source options:nil error:&e];
    if (!lib) { printf("client texture: no library: %s\n", e ? e.localizedDescription.UTF8String : "?"); return 1; }
    MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
    fd.name = @"client_copy";
    id<MTLFunction> fn = [lib newFunctionWithDescriptor:fd error:&e];
    id<MTLComputePipelineState> pso = fn ? [d newComputePipelineStateWithFunction:fn error:&e] : nil;
    if (!pso) { printf("client texture: no pipeline: %s\n", e ? e.localizedDescription.UTF8String : "?"); return 2; }
    id<MTLCommandQueue> queue = [d newCommandQueue];
    if (!queue) return 3;
    clientCaptureStderr();
    const BOOL noReuse = getenv("RN_DISABLE_ASSET_REUSE") != NULL;
    const char *sampleEnv = getenv("RN_MTL_CLIENT_TEXTURE_SAMPLE");
    const BOOL sampled = !noReuse && (!sampleEnv || strcmp(sampleEnv, "0") != 0);
    SEL tiled = sel_registerName("newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:");
    int fails = 0;
    const struct { NSUInteger w, h; } sizes[] = {{1280, 1024}, {64, 64}};
    for (unsigned s = 0; s < 2; s++) {
        const NSUInteger w = sizes[s].w, h = sizes[s].h, texel = 4, bpr = w * texel;
        const NSUInteger len = (h - 1) * bpr + w * texel;
        uint8_t *client = malloc(len), *out = malloc(len);
        if (!client || !out) { free(client); free(out); fails++; break; }
        for (NSUInteger i = 0; i < len; i++) client[i] = (uint8_t)(i * 131u + (i >> 3));
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = ((id (*)(id, SEL, void *, NSUInteger, id, NSUInteger, NSUInteger))objc_msgSend)(
            d, tiled, client, len, td, 0, bpr);
        MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        od.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> dst = tex ? [d newTextureWithDescriptor:od] : nil;
        if (!tex || !dst) {
            printf("  FAIL: %lux%lu texture over client memory %p, destination %p\n",
                   (unsigned long)w, (unsigned long)h, (__bridge void *)tex, (__bridge void *)dst);
            fails++;
        } else {
            const unsigned base = clientUploadCount();
            unsigned last = base;
            // RN_CLIENT_SAMPLE_STEP of rn_surface_rows.h: the sampled check covers one residue class of rows.
            enum { kSampleStep = 4 };
            if (sampled && w * texel * h >= (4u << 20)) {
                // An unchanged big texture costs one residue class of rows per command buffer: nothing uploads
                // after the first sync; a change as tall as the step is seen by the next check; any other change
                // within RN_CLIENT_SAMPLE_STEP command buffers.
                for (unsigned step = 0; step < 10; step++) {
                    if (step == 9) {
                        const NSUInteger y0 = h / 3;
                        for (unsigned r = 0; r < kSampleStep; r++) client[(y0 + r) * bpr + 8 * texel] ^= 0x5a;
                    }
                    const MTLCommandBufferStatus st = clientRunCb(queue, pso, tex, dst, w, h, bpr, out);
                    const unsigned uploads = clientUploadCount();
                    const unsigned want = last + (step == 0 || step == 9 ? 1 : 0);
                    const int bad = st != MTLCommandBufferStatusCompleted || memcmp(out, client, len) != 0;
                    printf("  %lux%lu cb%u: uploads %u -> %u (want %u), pixels %s\n",
                           (unsigned long)w, (unsigned long)h, step + 1, last, uploads, want, bad ? "WRONG" : "match");
                    if (bad || uploads != want) fails++;
                    last = uploads;
                }
                // One byte in the middle of the texture: the check whose residue class covers its row uploads.
                client[(h / 2) * bpr + (w / 2) * texel + 2] ^= 0x33;
                int detected = 0;
                for (unsigned attempt = 0; attempt < kSampleStep && !detected; attempt++) {
                    const MTLCommandBufferStatus st = clientRunCb(queue, pso, tex, dst, w, h, bpr, out);
                    const unsigned uploads = clientUploadCount();
                    const int bad = st != MTLCommandBufferStatusCompleted;
                    printf("  %lux%lu change cb%u: uploads %u -> %u%s\n", (unsigned long)w, (unsigned long)h,
                           attempt + 1, last, uploads, uploads > last ? " (uploaded)" : "");
                    if (uploads > last) {
                        detected = 1;
                        if (bad || memcmp(out, client, len) != 0) {
                            printf("  %lux%lu change cb%u: pixels WRONG\n", (unsigned long)w, (unsigned long)h, attempt + 1);
                            fails++;
                        }
                    }
                    last = uploads;
                }
                if (!detected) {
                    printf("  %lux%lu: the one-byte change was not uploaded within %u command buffers\n",
                           (unsigned long)w, (unsigned long)h, kSampleStep);
                    fails++;
                }
            } else {
                for (unsigned step = 0; step < 4; step++) {
                    // step 2 changes one byte of the last row before the command buffer.
                    if (step == 2) client[(h - 1) * bpr + (w - 1) * texel + 1] ^= 0x5a;
                    const MTLCommandBufferStatus st = clientRunCb(queue, pso, tex, dst, w, h, bpr, out);
                    const unsigned uploads = clientUploadCount();
                    const unsigned want = last + ((step == 0 || step == 2 || noReuse) ? 1 : 0);
                    const int bad = st != MTLCommandBufferStatusCompleted || memcmp(out, client, len) != 0;
                    printf("  %lux%lu cb%u: uploads %u -> %u (want %u), pixels %s\n",
                           (unsigned long)w, (unsigned long)h, step + 1, last, uploads, want, bad ? "WRONG" : "match");
                    if (bad || uploads != want) fails++;
                    last = uploads;
                }
            }
        }
        free(client); free(out);
    }
    clientRestoreStderr();
    printf("client-memory textures through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
    return fails ? 1 : 0;
}

static int attachmentTest(id<MTLDevice> device) {
    const NSUInteger samples = [device supportsTextureSampleCount:4] ? 4 : 2;
    if (![device supportsTextureSampleCount:samples]) return 1;
    MTLTextureDescriptor *colorDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
    colorDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> resolved = [device newTextureWithDescriptor:colorDesc];
    colorDesc.storageMode = MTLStorageModePrivate;
    colorDesc.textureType = MTLTextureType2DMultisample;
    colorDesc.sampleCount = samples;
    id<MTLTexture> color = [device newTextureWithDescriptor:colorDesc];
    MTLTextureDescriptor *depthDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
    depthDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> depth = [device newTextureWithDescriptor:depthDesc];
    if (!resolved || !color || !depth || color.sampleCount != samples) return 2;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = 0.25;
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return 3;
    [encoder endEncoding];
    pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].resolveTexture = resolved;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) return 4;
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return 5;
    const MTLRegion pixel = MTLRegionMake2D(15, 15, 1, 1);
    uint32_t rgba = 0;
    float z = 0;
    [resolved getBytes:&rgba bytesPerRow:4 fromRegion:pixel mipmapLevel:0];
    [depth getBytes:&z bytesPerRow:4 fromRegion:pixel mipmapLevel:0];
    printf("Metal attachment output: %lux MSAA resolved to %08x, depth %.2f\n", (unsigned long)samples, rgba, z);
    return rgba != 0xffff0000 || z != 0.25f;
}

static int fenceTest(id<MTLDevice> device) {
    id<MTLCommandQueue> first = [device newCommandQueue], second = [device newCommandQueue];
    id<MTLFence> fence = [device newFence];
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    id<MTLBuffer> destination = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    if (!first || !second || !fence || !texture || !destination || fence.device != device) return 1;
    id<MTLCommandBuffer> producer = [first commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
    id<MTLRenderCommandEncoder> render = [producer renderCommandEncoderWithDescriptor:pass];
    [render updateFence:fence afterStages:MTLRenderStageFragment];
    [render endEncoding];
    id<MTLCommandBuffer> consumer = [second commandBuffer];
    id<MTLBlitCommandEncoder> copy = [consumer blitCommandEncoder];
    [copy waitForFence:fence];
    [copy copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                  toBuffer:destination destinationOffset:0 destinationBytesPerRow:32 destinationBytesPerImage:256];
    [copy endEncoding];
    dispatch_semaphore_t started = dispatch_semaphore_create(0), done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        dispatch_semaphore_signal(started);
        [consumer commit];
        [consumer waitUntilCompleted];
        dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(started, DISPATCH_TIME_FOREVER);
    const BOOL premature = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 40 * NSEC_PER_MSEC)) == 0;
    [producer commit];
    if (premature || dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC))) return 2;
    [producer waitUntilCompleted];
    if (producer.status != MTLCommandBufferStatusCompleted || consumer.status != MTLCommandBufferStatusCompleted) return 3;
    const uint32_t *pixels = destination.contents;
    for (unsigned i = 0; i < 64; i++) if (pixels[i] != 0xff00ff00) return 4;
    id<MTLCommandBuffer> invalid = [first commandBuffer];
    id<MTLComputeCommandEncoder> compute = [invalid computeCommandEncoder];
    [compute waitForFence:[device newFence]];
    [compute endEncoding];
    [invalid commit];
    [invalid waitUntilCompleted];
    printf("render-to-blit fence ordered 64 pixels across queues, unsignaled fence status %ld\n", (long)invalid.status);
    return invalid.status != MTLCommandBufferStatusError;
}

static int gpuSyncTest(id<MTLDevice> device) {
    enum { bytes = 256, guard = 4 };
    id<MTLCommandQueue> producerQueue = [device newCommandQueue], consumerQueue = [device newCommandQueue];
    id<MTLBuffer> src = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> dst = [device newBufferWithLength:bytes + 2 * guard options:MTLResourceStorageModeShared];
    id<MTLFence> fence = [device newFence];
    id<MTLEvent> event = [device newEvent];
    if (!producerQueue || !consumerQueue || !src || !dst || !dst.contents || !fence || !event) return 1;
    uint8_t *output = dst.contents;
    BOOL (^matches)(uint8_t) = ^BOOL(uint8_t value) {
        for (unsigned i = 0; i < dst.length; i++) {
            const uint8_t expected = i >= guard && i < guard + bytes ? value : 0xa5;
            if (output[i] != expected) return NO;
        }
        return YES;
    };
    void (^copy)(id<MTLBlitCommandEncoder>) = ^(id<MTLBlitCommandEncoder> encoder) {
        [encoder copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:guard size:bytes];
    };
    for (unsigned test = 0; test < 2; test++) {
        const uint8_t value = (uint8_t)(0x40 + test);
        memset(output, 0xa5, dst.length);
        id<MTLCommandBuffer> cb = [producerQueue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit fillBuffer:src range:NSMakeRange(0, bytes) value:value];
        if (test == 0) [blit updateFence:fence];
        [blit endEncoding];
        if (test == 1) {
            [cb encodeSignalEvent:event value:5];
            [cb encodeWaitForEvent:event value:4];
        }
        blit = [cb blitCommandEncoder];
        if (test == 0) [blit waitForFence:fence];
        copy(blit);
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || !matches(value)) {
            fprintf(stderr, "GPU sync: %s pair failed (%ld)\n", test ? "event" : "fence", (long)cb.status);
            return 2;
        }
    }

    // The value 5 came from the paired event signal. The next wait requires
    // 6 and is submitted before the second queue can even encode its signal.
    memset(output, 0xa5, dst.length);
    id<MTLCommandBuffer> waiting = [consumerQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [waiting blitCommandEncoder];
    [blit fillBuffer:src range:NSMakeRange(0, bytes) value:0x27];
    [blit endEncoding];
    [waiting encodeSignalEvent:event value:5];  // insufficient for the following wait
    [waiting encodeWaitForEvent:event value:6];
    blit = [waiting blitCommandEncoder];
    copy(blit);
    [blit endEncoding];
    dispatch_semaphore_t started = dispatch_semaphore_create(0), done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        dispatch_semaphore_signal(started);
        [waiting commit];
        [waiting waitUntilCompleted];
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC))) return 3;
    const BOOL premature = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_MSEC)) == 0;
    if (waiting.status < MTLCommandBufferStatusCommitted || premature || !matches(0xa5)) {
        fprintf(stderr, "GPU sync: consumer did not remain pending at the event wait\n");
        return 3;
    }
    id<MTLCommandBuffer> signalling = [producerQueue commandBuffer];
    blit = [signalling blitCommandEncoder];
    [blit fillBuffer:src range:NSMakeRange(0, bytes) value:0x73];
    [blit endEncoding];
    [signalling encodeSignalEvent:event value:6];
    [signalling commit];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC))) return 4;
    [signalling waitUntilCompleted];
    if (waiting.status != MTLCommandBufferStatusCompleted || signalling.status != MTLCommandBufferStatusCompleted ||
        !matches(0x73)) return 4;

    // With RN_MTL_NOCOPY_HOST_IMPORT=0 this buffer needs a host upload in the
    // segment after the pair. Change the original memory after creating it.
    const size_t pageSize = (size_t)getpagesize();
    void *host = NULL;
    if (posix_memalign(&host, pageSize, pageSize)) return 5;
    memset(host, 0, pageSize);
    id<MTLBuffer> tail = [device newBufferWithBytesNoCopy:host length:pageSize options:MTLResourceStorageModeShared
        deallocator:^(void *pointer, NSUInteger length) { (void)length; free(pointer); }];
    if (!tail) { free(host); return 5; }
    memset(host, 0x96, pageSize);
    id<MTLCommandBuffer> cb = [producerQueue commandBuffer];
    blit = [cb blitCommandEncoder];
    [blit fillBuffer:src range:NSMakeRange(0, bytes) value:0x56];
    [blit endEncoding];
    [cb encodeSignalEvent:event value:7];
    [cb encodeWaitForEvent:event value:7];
    blit = [cb blitCommandEncoder];
    copy(blit);
    [blit copyFromBuffer:tail sourceOffset:0 toBuffer:dst destinationOffset:guard size:bytes];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || !matches(0x96)) return 5;
    puts("GPU sync: same-buffer fence and event pairs, late cross-queue event producer, host import after the pair, and buffer guards passed");
    return 0;
}

static int sharedBufferRounds(id<MTLDevice> device, id<MTLSharedEvent> event, id<MTLBuffer> shared, BOOL peer) {
    enum { rounds = 8, bytes = 128, guard = 4 };
    id<MTLCommandQueue> queue = [device newCommandQueue];
    const NSUInteger page = shared.length;
    id<MTLBuffer> local = [device newBufferWithLength:peer ? page + 2 * guard : bytes
        options:peer ? MTLResourceStorageModeShared : MTLResourceStorageModePrivate];
    if (!queue || !local || (peer && !local.contents)) return 1;
    for (uint64_t round = 0; round <= rounds; round++) {
        @autoreleasepool {
            uint64_t ready = 3 * round + 1;
            uint8_t value = 17 + 29 * round;
            const BOOL partialFailure = round == rounds;
            if (peer) {
                memset(local.contents, 0x5a, local.length);
            } else if (![event waitUntilSignaledValue:ready timeoutMS:3000]) {
                fprintf(stderr, "shared-buffer-handoff: consumer did not reach round %llu\n", round);
                return 2;
            }
            id<MTLCommandBuffer> command = [queue commandBuffer];
            if (peer) [command encodeWaitForEvent:event value:ready + 1];
            id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
            if (!blit) return 1;
            if (peer) {
                [blit copyFromBuffer:shared sourceOffset:0 toBuffer:local destinationOffset:guard size:page];
            } else {
                [blit fillBuffer:local range:NSMakeRange(0, bytes) value:value];
                [blit copyFromBuffer:local sourceOffset:0 toBuffer:shared destinationOffset:guard size:bytes];
            }
            [blit endEncoding];
            [command encodeSignalEvent:event value:ready + (peer ? 2 : 1)];
            if (partialFailure && !peer) {
                // The first segment must remain visible. The second segment
                // is rejected before submission, including its guard write.
                blit = [command blitCommandEncoder];
                [blit fillBuffer:shared range:NSMakeRange(0, guard) value:0xef];
                [blit fillBuffer:shared range:NSMakeRange(page, guard) value:0xef];
                [blit endEncoding];
                [command encodeSignalEvent:event value:ready + 3];
            }
            [command commit];
            // The producer may submit only after the peer has committed its wait.
            if (peer) event.signaledValue = ready;
            [command waitUntilCompleted];
            const BOOL rejected = partialFailure && !peer;
            if (command.status != (rejected ? MTLCommandBufferStatusError : MTLCommandBufferStatusCompleted) ||
                (rejected && ![command.error.localizedDescription containsString:@"outside the buffer"])) {
                fprintf(stderr, "shared-buffer-handoff: %s round %llu: %s\n", peer ? "consumer" : "producer", round,
                    command.error.localizedDescription.UTF8String ?: "command failed");
                return 2;
            }
            if (!peer) continue;
            const uint8_t *observed = local.contents;
            for (NSUInteger i = 0; i < local.length; i++) {
                uint8_t expected = 0x5a;
                if (i >= guard && i < page + guard)
                    expected = i >= 2 * guard && i < 2 * guard + bytes ? value : 0xa5;
                if (observed[i] == expected) continue;
                fprintf(stderr, "shared-buffer-handoff: round %llu byte %lu got %02x, expected %02x\n",
                    round, (unsigned long)i, observed[i], expected);
                return 3;
            }
            if (partialFailure && [event waitUntilSignaledValue:ready + 3 timeoutMS:200]) {
                fprintf(stderr, "shared-buffer-handoff: failed segment published a success signal\n");
                return 3;
            }
        }
    }
    return 0;
}

static int sharedBufferHandoff(id<MTLDevice> device, NSString *executable, NSString *bundle, NSString *peerPath) {
    const BOOL peer = peerPath != nil;
    const size_t page = getpagesize(), size = 2 * page;
    char scratch[] = "/tmp/rednavi-buffer-handoff.XXXXXX";
    int fd = peer ? open(peerPath.fileSystemRepresentation, O_RDWR) : mkstemp(scratch);
    if (fd < 0) { perror("shared-buffer-handoff open"); return 1; }
    struct stat info;
    BOOL sized = peer ? fstat(fd, &info) == 0 && info.st_size == (off_t)size : ftruncate(fd, size) == 0;
    uint8_t *storage = sized ? mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    NSString *path = peer ? peerPath : @(scratch);
    if (storage == MAP_FAILED) {
        if (!peer) unlink(scratch);
        return 1;
    }

    id<MTLBuffer> shared = [device newBufferWithBytesNoCopy:storage + page length:page options:MTLResourceStorageModeShared
        deallocator:^(void *pointer, NSUInteger length) { munmap(storage, size); }];
    if (!shared) {
        munmap(storage, size);
        if (!peer) unlink(scratch);
        return 1;
    }
    NSError *error = nil;
    uint32_t *archiveSize = (uint32_t *)storage;
    if (peer) {
        if (!*archiveSize || *archiveSize > page - sizeof(*archiveSize)) return 1;
        NSData *archive = [NSData dataWithBytes:storage + sizeof(*archiveSize) length:*archiveSize];
        MTLSharedEventHandle *handle = [NSKeyedUnarchiver unarchivedObjectOfClass:[MTLSharedEventHandle class] fromData:archive error:&error];
        id<MTLSharedEvent> event = handle ? [device newSharedEventWithHandle:handle] : nil;
        return event ? sharedBufferRounds(device, event, shared, YES) : 1;
    }

    id<MTLSharedEvent> event = [device newSharedEvent];
    MTLSharedEventHandle *handle = [event newSharedEventHandle];
    NSData *archive = handle ? [NSKeyedArchiver archivedDataWithRootObject:handle requiringSecureCoding:YES error:&error] : nil;
    if (!archive.length || archive.length > page - sizeof(*archiveSize)) {
        unlink(scratch);
        return 1;
    }
    *archiveSize = (uint32_t)archive.length;
    memcpy(storage + sizeof(*archiveSize), archive.bytes, archive.length);
    memset(storage + page, 0xa5, page);

    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:executable];
    task.arguments = @[bundle, @"--shared-buffer-peer", path];
    int result = 1;
    if ([task launchAndReturnError:&error]) {
        result = sharedBufferRounds(device, event, shared, NO);
        if (result && task.running) [task terminate];
        [task waitUntilExit];
        if (!result) result = task.terminationStatus;
    } else {
        fprintf(stderr, "shared-buffer-handoff: %s\n", error.localizedDescription.UTF8String);
    }
    unlink(scratch);
    if (!result) puts("shared-buffer-handoff: eight GPU handoffs and one partial failure; data, guards and event values exact");
    return result;
}

static void encodeSubmitWaitPass(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> pipeline,
                                 id<MTLFence> fence, BOOL producer, id<MTLBuffer> pixelsInput, uint32_t wordIndex, uint32_t want) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = producer ? MTLLoadActionClear : MTLLoadActionLoad;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (fence && !producer) [enc waitForFence:fence beforeStages:MTLRenderStageFragment];
    [enc setRenderPipelineState:pipeline];
    if (pixelsInput) {
        const uint32_t check[] = {wordIndex, want};
        [enc setFragmentBuffer:pixelsInput offset:0 atIndex:0];
        [enc setFragmentBytes:check length:sizeof(check) atIndex:1];
    }
    [enc setScissorRect:(MTLScissorRect){producer ? 0 : 2, 0, 2, target.height}];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    if (fence && producer) [enc updateFence:fence afterStages:MTLRenderStageFragment];
    [enc endEncoding];
}

static void encodeSubmitWaitTextureCopies(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst,
                                          id<MTLFence> fence, BOOL producer) {
    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
    if (fence && !producer) [enc waitForFence:fence];
    const NSUInteger width = src.width, height = src.height;
    [enc copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(producer ? 0 : 1, 0, 0)
              sourceSize:MTLSizeMake(producer ? width : width - 1, height, 1)
               toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    if (!producer) {
        // Move the first column to the opposite edge after shifting the others.
        [enc copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(1, height, 1)
                   toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(width - 1, 0, 0)];
    }
    if (fence && producer) [enc updateFence:fence];
    [enc endEncoding];
}

static void submitWaitMipColor(NSUInteger side, NSUInteger x, NSUInteger y, uint8_t color[4]) {
    color[0] = side == 1 ? 96 : (x < side / 2 ? 32 : 160);
    color[1] = side == 1 ? 128 : (y < side / 2 ? 64 : 192);
    color[2] = 96;
    color[3] = 255;
}

static int checkSubmitWaitMips(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLTexture> target) {
    const NSUInteger pitch = 256, slotSize = pitch * target.height;
    const NSUInteger levels = target.mipmapLevelCount;
    id<MTLBuffer> buffer = [device newBufferWithLength:levels * slotSize options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    if (!buffer || !commands) return 2;
    id<MTLBlitCommandEncoder> enc = [commands blitCommandEncoder];
    for (NSUInteger level = 0; level < levels; level++) {
        const NSUInteger side = target.width >> level;
        [enc copyFromTexture:target sourceSlice:0 sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0)
                  sourceSize:MTLSizeMake(side, side, 1) toBuffer:buffer destinationOffset:level * slotSize
       destinationBytesPerRow:pitch destinationBytesPerImage:slotSize];
    }
    [enc endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return 5;
    const uint8_t *data = buffer.contents;
    if (!data) return 2;
    for (NSUInteger level = 0; level < levels; level++) {
        const NSUInteger side = target.width >> level;
        for (NSUInteger y = 0; y < side; y++) for (NSUInteger x = 0; x < side; x++) {
            uint8_t expected[4];
            submitWaitMipColor(side, x, y, expected);
            const uint8_t *pixel = data + level * slotSize + y * pitch + x * 4;
            if (memcmp(pixel, expected, sizeof(expected))) {
                fprintf(stderr, "submit-sync mip %lu pixel (%lu,%lu): %u,%u,%u,%u expected %u,%u,%u,%u\n",
                    (unsigned long)level, (unsigned long)x, (unsigned long)y,
                    pixel[0], pixel[1], pixel[2], pixel[3], expected[0], expected[1], expected[2], expected[3]);
                return 6;
            }
        }
        fprintf(stderr, "submit-sync mip=%lu pixels=%lu matched\n", (unsigned long)level, (unsigned long)(side * side));
    }
    return 0;
}

typedef enum {
    RNSubmitWaitBlit, RNSubmitWaitRender, RNSubmitWaitMixed, RNSubmitWaitTextureCopy, RNSubmitWaitBufferTexture, RNSubmitWaitMipmaps,
    RNSubmitWaitCompute
} RNSubmitWaitMode;

static int gpuSubmitWaitTest(id<MTLDevice> device, RNSubmitWaitMode mode) {
    enum { size = 8, bytes = size * size * 4, guard = 4, readbackStride = 256, inputOffset = 16, outputOffset = 32, computeWords = 13 };
    setenv("RN_MTL_TEST_RETIRE_DELAY_MS", "150", 0);
    id<MTLCommandQueue> producers = [device newCommandQueue], consumers = [device newCommandQueue];
    if (!producers || !consumers) return 1;
    const BOOL mixed = mode == RNSubmitWaitMixed;
    const BOOL textureCopy = mode == RNSubmitWaitTextureCopy;
    const BOOL bufferTexture = mode == RNSubmitWaitBufferTexture;
    const BOOL mipmaps = mode == RNSubmitWaitMipmaps;
    const BOOL compute = mode == RNSubmitWaitCompute;
    const BOOL producerGeneratesMips = mipmaps && getenv("RN_GPU_MIP_WAIT_PRODUCER_GENERATES");
    const BOOL render = mode == RNSubmitWaitRender || mixed || textureCopy;
    const BOOL hasTexture = render || bufferTexture || mipmaps, bufferBlit = mode == RNSubmitWaitBlit || mixed;
    const BOOL downloadProducer = bufferTexture && getenv("RN_GPU_BUFFER_TEXTURE_WAIT_DOWNLOAD_FIRST");
    const BOOL repack = bufferTexture && !downloadProducer && getenv("RN_GPU_BUFFER_TEXTURE_WAIT_REPACK_TEST");
    const NSUInteger outputStride = readbackStride + (repack ? 1 : 0);
    const BOOL producerBlitFirst = mixed && getenv("RN_GPU_MIXED_WAIT_BLIT_FIRST");
    const BOOL staged = hasTexture && getenv("RN_GPU_RENDER_WAIT_STAGED_TEST");
    const BOOL controlOnly = staged || repack;
    MTLTextureDescriptor *texDesc = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    id<MTLRenderPipelineState> mixedPipeline = nil;
    id<MTLComputePipelineState> computePipeline = nil;
    if (compute) {
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "kernel void sync_compute(const device uint *in [[buffer(0)]], device uint *out [[buffer(1)]],"
             "                         uint i [[thread_position_in_grid]]) { if (i < 13) out[i+1] = in[i+1] * 3 + 7; }"
                                                   options:nil error:&error];
        id<MTLFunction> function = [library newFunctionWithName:@"sync_compute"];
        if (function) computePipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!computePipeline) {
            fprintf(stderr, "submit-sync compute pipeline: %s\n", error.localizedDescription.UTF8String ?: "unavailable");
            return 1;
        }
    }
    if (render) {
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "vertex float4 sync_vertex(uint id [[vertex_id]]) {\n"
             "  return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
             "}\n"
             "fragment float4 sync_fragment() { return float4(1.0, 0.0, 0.0, 1.0); }\n"
             "fragment float4 sync_mixed(const device uint *words [[buffer(0)]], constant uint2 &check [[buffer(1)]]) {\n"
             "  return words[check.x] == check.y ? float4(1, 0, 0, 1) : float4(0, 0, 1, 1);\n"
             "}\n" options:nil error:&error];
        if (library) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [library newFunctionWithName:@"sync_vertex"];
            pd.fragmentFunction = [library newFunctionWithName:@"sync_fragment"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            if (pipeline && mixed) {
                pd.fragmentFunction = [library newFunctionWithName:@"sync_mixed"];
                mixedPipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            }
        }
        if (!pipeline || (mixed && !mixedPipeline)) {
            fprintf(stderr, "submit-sync render pipeline: %s\n", error.localizedDescription.UTF8String ?: "unavailable");
            return 1;
        }
    }
    if (hasTexture) {
        texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:size height:size mipmapped:mipmaps];
        texDesc.usage = render ? MTLTextureUsageRenderTarget : MTLTextureUsageUnknown;
        texDesc.storageMode = MTLStorageModePrivate;
    }
    const char *names[] = {"event", "fence", "shared"};
    for (unsigned kind = 0; kind < (controlOnly ? 1u : 3u); kind++) {
        for (unsigned waitFirst = 0; waitFirst < (controlOnly ? 1u : 2u); waitFirst++) @autoreleasepool {
            id<MTLEvent> event = kind == 0 ? [device newEvent] : nil;
            id<MTLFence> fence = kind == 1 ? [device newFence] : nil;
            id<MTLSharedEvent> shared = kind == 2 ? [device newSharedEvent] : nil;
            if (!(event || fence || shared)) return 2;
            if (shared) event = shared;
            const uint8_t value = 0x42 + 2 * kind + waitFirst;
            id<MTLTexture> target = nil;
            id<MTLBuffer> dst = nil;
            uint8_t *output = NULL;
            id<MTLCommandBuffer> producer = [producers commandBuffer], consumer = [consumers commandBuffer];
            if (!producer || !consumer) return 2;
            id<MTLBuffer> src = nil;
            id<MTLBuffer> scratch = nil, bridge = nil;
            if (compute) {
                const NSUInteger length = (computeWords + 2) * sizeof(uint32_t);
                src = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
                scratch = [device newBufferWithLength:length options:MTLResourceStorageModePrivate];
                bridge = [device newBufferWithLength:length options:MTLResourceStorageModePrivate];
                dst = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
                uint32_t *seed = src.contents;
                output = dst.contents;
                if (!seed || !scratch || !bridge || !output) return 2;
                for (unsigned i = 0; i < computeWords; i++) seed[i + 1] = i * 11u + value;
                memset(output, 0xa5, dst.length);
            }
            if (hasTexture) {
                target = [device newTextureWithDescriptor:texDesc];
                if (!target) return 2;
            }
            id<MTLTexture> copied = textureCopy ? [device newTextureWithDescriptor:texDesc] : nil;
            id<MTLTexture> result = textureCopy || downloadProducer || producerGeneratesMips ?
                [device newTextureWithDescriptor:texDesc] : target;
            if ((hasTexture && !result) || (textureCopy && !copied)) return 2;
            if (mipmaps) {
                if (target.mipmapLevelCount != 4 || result.mipmapLevelCount != 4) return 2;
                src = [device newBufferWithLength:size * readbackStride options:MTLResourceStorageModeShared];
                uint8_t *seed = src.contents;
                if (!seed) return 2;
                for (unsigned y = 0; y < size; y++) for (unsigned x = 0; x < size; x++)
                    submitWaitMipColor(size, x, y, seed + y * readbackStride + x * 4);
            }
            if (bufferBlit) {
                src = [device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
                dst = [device newBufferWithLength:bytes + 2 * guard options:MTLResourceStorageModeShared];
                output = dst.contents;
                if (!src || !output) return 2;
                memset(output, 0xa5, dst.length);
            }
            if (bufferTexture) {
                src = [device newBufferWithLength:inputOffset + size * readbackStride options:MTLResourceStorageModeShared];
                dst = [device newBufferWithLength:outputOffset + size * outputStride + guard options:MTLResourceStorageModeShared];
                uint8_t *seed = src.contents;
                output = dst.contents;
                if (!seed || !output) return 2;
                memset(seed, 0x7b, src.length);
                memset(output, 0xa5, dst.length);
                for (unsigned y = 0; y < size; y++) for (unsigned x = 0; x < size; x++) {
                    const BOOL red = ((x ^ y) & 1u) == 0;
                    const uint8_t color[4] = {red ? 255 : 0, red ? 0 : 255, 0, 255};
                    memcpy(seed + inputOffset + y * readbackStride + x * 4, color, sizeof(color));
                }
            }
            void (^encodeWork)(id<MTLCommandBuffer>, BOOL, BOOL) = ^(id<MTLCommandBuffer> cb, BOOL producing, BOOL blitFirst) {
                if (compute) {
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    if (fence && !producing) [enc waitForFence:fence];
                    [enc setComputePipelineState:computePipeline];
                    if (producing) {
                        [enc setBuffer:src offset:0 atIndex:0];
                        [enc setBuffer:scratch offset:0 atIndex:1];
                        [enc dispatchThreadgroups:MTLSizeMake(computeWords, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                    }
                    [enc setBuffer:producing ? scratch : bridge offset:0 atIndex:0];
                    [enc setBuffer:producing ? bridge : dst offset:0 atIndex:1];
                    [enc dispatchThreads:MTLSizeMake(computeWords, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
                    if (fence && producing) [enc updateFence:fence];
                    [enc endEncoding];
                    return;
                }
                if (mipmaps) {
                    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
                    if (fence && !producing) [enc waitForFence:fence];
                    if (producing) {
                        [enc copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:readbackStride sourceBytesPerImage:readbackStride * size
                                 sourceSize:MTLSizeMake(size, size, 1) toTexture:target destinationSlice:0 destinationLevel:0
                           destinationOrigin:MTLOriginMake(0, 0, 0)];
                    }
                    if (producing == producerGeneratesMips) [enc generateMipmapsForTexture:target];
                    else if (!producing) {
                        [enc copyFromTexture:target sourceSlice:0 sourceLevel:0 toTexture:result
                            destinationSlice:0 destinationLevel:0 sliceCount:1 levelCount:target.mipmapLevelCount];
                    }
                    if (fence && producing) [enc updateFence:fence];
                    [enc endEncoding];
                    return;
                }
                if (bufferTexture) {
                    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
                    if (fence && !producing) [enc waitForFence:fence];
                    if (producing || downloadProducer) {
                        [enc copyFromBuffer:producing ? src : dst sourceOffset:producing ? inputOffset : outputOffset
                          sourceBytesPerRow:producing ? readbackStride : outputStride
                        sourceBytesPerImage:size * (producing ? readbackStride : outputStride)
                                 sourceSize:MTLSizeMake(size, size, 1) toTexture:producing ? target : result
                            destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                    }
                    if (producing == downloadProducer) {
                        [enc copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                                  sourceSize:MTLSizeMake(size, size, 1) toBuffer:dst destinationOffset:outputOffset
                       destinationBytesPerRow:outputStride destinationBytesPerImage:outputStride * size];
                    }
                    if (fence && producing) [enc updateFence:fence];
                    [enc endEncoding];
                    return;
                }
                if (textureCopy) {
                    if (producing) encodeSubmitWaitPass(cb, target, pipeline, nil, YES, nil, 0, 0);
                    encodeSubmitWaitTextureCopies(cb, producing ? target : copied, producing ? copied : result, fence, producing);
                    return;
                }
                const BOOL renderFirst = target && !blitFirst;
                // A fence wait belongs to the first encoder, an update to the last.
                const BOOL fenceOnRender = target && (!src || (producing ? blitFirst : renderFirst));
                const uint32_t word = (uint32_t)value * 0x01010101u;
                if (renderFirst) {
                    id<MTLBuffer> input = producing ? nil : src;
                    encodeSubmitWaitPass(cb, target, input ? mixedPipeline : pipeline,
                                         fenceOnRender ? fence : nil, producing, input, 0, word);
                }
                if (src) {
                    id<MTLBlitCommandEncoder> enc = [cb blitCommandEncoder];
                    if (!producing && fence && !fenceOnRender) [enc waitForFence:fence];
                    if (producing) [enc fillBuffer:src range:NSMakeRange(0, bytes) value:value];
                    else [enc copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:guard size:bytes];
                    if (producing && fence && !fenceOnRender) [enc updateFence:fence];
                    [enc endEncoding];
                }
                if (target && blitFirst) {
                    encodeSubmitWaitPass(cb, target, mixedPipeline, fenceOnRender ? fence : nil,
                                         producing, producing ? src : dst, producing ? 0 : guard / 4, word);
                }
            };
            encodeWork(producer, YES, producerBlitFirst);
            if (event) [producer encodeSignalEvent:event value:4];
            if (event) [consumer encodeWaitForEvent:event value:3];
            encodeWork(consumer, NO, mixed && !producerBlitFirst);

            fprintf(stderr, "submit-sync case=%s-%s\n", names[kind], waitFirst ? "wait-first" : "producer-first");
            if (waitFirst) {
                [consumer commit];
                // Existing fence callers may wait for this notification
                // before committing the command that updates the fence.
                if (fence) [consumer waitUntilScheduled];
                usleep(30 * 1000);
                const MTLCommandBufferStatus expected = fence ? MTLCommandBufferStatusScheduled : MTLCommandBufferStatusCommitted;
                if (consumer.status != expected || (output && output[bufferTexture ? outputOffset : guard] != 0xa5)) {
                    fprintf(stderr, "consumer progressed before its signal was submitted (%ld)\n", (long)consumer.status);
                    return 3;
                }
                [producer commit];
            } else {
                [producer commit];
                [producer waitUntilScheduled];
                // The commands share storage. A barrier can order their
                // access while producer retirement is delayed on the host.
                if (producer.status != MTLCommandBufferStatusScheduled || (shared && shared.signaledValue)) return 4;
                [consumer commit];
            }
            [consumer waitUntilCompleted];
            [producer waitUntilCompleted];
            if (consumer.status != MTLCommandBufferStatusCompleted || producer.status != MTLCommandBufferStatusCompleted ||
                (shared && shared.signaledValue != 4)) {
                fprintf(stderr, "submit-sync completion: producer %s, consumer %s\n",
                    producer.error.localizedDescription.UTF8String ?: "no error",
                    consumer.error.localizedDescription.UTF8String ?: "no error");
                return 5;
            }
            if (mipmaps) {
                fprintf(stderr, "submit-sync readback\n");
                const int status = checkSubmitWaitMips(device, consumers, result);
                if (status) return status;
            } else if (hasTexture) {
                fprintf(stderr, "submit-sync readback\n");
                id<MTLBuffer> readback = [device newBufferWithLength:readbackStride * size options:MTLResourceStorageModeShared];
                const uint8_t *pixels = readback.contents;
                if (!pixels) return 2;
                id<MTLCommandBuffer> read = [consumers commandBuffer];
                id<MTLBlitCommandEncoder> blit = [read blitCommandEncoder];
                [blit copyFromTexture:result sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(size, size, 1) toBuffer:readback destinationOffset:0
               destinationBytesPerRow:readbackStride destinationBytesPerImage:readbackStride * size];
                [blit endEncoding];
                [read commit];
                [read waitUntilCompleted];
                if (read.status != MTLCommandBufferStatusCompleted) return 5;
                for (unsigned i = 0; i < size * size; i++) {
                    const unsigned x = i % size;
                    const BOOL red = bufferTexture ? ((x ^ (i / size)) & 1u) == 0 :
                        textureCopy ? x == 0 || x == size - 1 : x < 4;
                    const uint8_t expected[4] = {red ? 255 : 0, red ? 0 : 255, 0, 255};
                    const uint8_t *pixel = pixels + (i / size) * readbackStride + (i % size) * 4;
                    if (memcmp(pixel, expected, sizeof(expected))) {
                        fprintf(stderr, "submit-sync %s: pixel (%u,%u) was %u,%u,%u,%u\n", names[kind],
                            i % size, i / size, pixel[0], pixel[1], pixel[2], pixel[3]);
                        return 6;
                    }
                }
                fprintf(stderr, "submit-sync pixels: %u red, %u green\n", textureCopy ? 16u : 32u, textureCopy ? 48u : 32u);
            }
            if (compute) {
                const uint32_t *words = (const uint32_t *)output;
                if (words[0] != 0xa5a5a5a5u || words[computeWords + 1] != 0xa5a5a5a5u) return 6;
                for (unsigned i = 0; i < computeWords; i++) {
                    const uint32_t expected = (i * 11u + value) * 27u + 91u;
                    if (words[i + 1] != expected) {
                        fprintf(stderr, "submit-sync compute word %u: %u expected %u\n", i, words[i + 1], expected);
                        return 6;
                    }
                }
                fprintf(stderr, "submit-sync compute: %u output words and 2 guards matched\n", computeWords);
                continue;
            }
            for (unsigned i = 0; output && i < dst.length; i++) {
                uint8_t expected = 0xa5;
                if (bufferTexture && i >= outputOffset) {
                    const NSUInteger row = (i - outputOffset) / outputStride, column = (i - outputOffset) % outputStride;
                    if (row < size && column < size * 4) {
                        const BOOL red = (((column / 4) ^ row) & 1u) == 0;
                        const uint8_t color[4] = {red ? 255 : 0, red ? 0 : 255, 0, 255};
                        expected = color[column % 4];
                    }
                } else if (!bufferTexture && i >= guard && i < guard + bytes) {
                    expected = value;
                }
                if (output[i] != expected) {
                    fprintf(stderr, "submit-sync %s: byte %u was %u, expected %u\n", names[kind], i, output[i], expected);
                    return 6;
                }
            }
            if (mixed) fprintf(stderr, "submit-sync buffer: %u payload bytes and %u guard bytes matched\n", bytes, 2 * guard);
            if (bufferTexture) fprintf(stderr, "submit-sync buffer: %u payload bytes and %lu padding/guard bytes matched\n",
                bytes, (unsigned long)(dst.length - bytes));
        }
    }
    if (compute) puts("submit-sync: direct compute waits passed with all words and guards exact");
    else if (repack) puts("submit-sync: buffer/texture row repacking passed with all pixels and buffer bytes exact");
    else if (mipmaps) puts(staged ? "submit-sync: staged mipmap generation passed" : "submit-sync: mipmap waits passed with every level exact");
    else if (staged) puts(bufferTexture ? "submit-sync: staged buffer/texture transfer passed" : "submit-sync: staged render target passed");
    else if (bufferTexture) puts("submit-sync: buffer/texture waits passed with all pixels and buffer bytes exact");
    else if (textureCopy) puts("submit-sync: texture copy waits passed with all pixels exact");
    else if (mixed) puts("submit-sync: mixed render/blit waits passed with all pixels and buffer bytes exact");
    else if (render) puts("submit-sync: both submission orders for fence, device event, and shared event passed with all pixels exact");
    else puts("submit-sync: both submission orders for fence, device event, and shared event passed with all guards intact");
    return 0;
}

static int textureSubresourceTest(id<MTLDevice> device) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:8 height:8 mipmapped:YES];
    desc.textureType = MTLTextureType2DArray;
    desc.arrayLength = 2;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    if (!texture || texture.textureType != MTLTextureType2DArray || texture.mipmapLevelCount != 4 || texture.arrayLength != 2) return 1;
    uint32_t colors[64];
    const uint32_t want[] = {0xffff0000, 0xff00ff00};
    for (NSUInteger slice = 0; slice < 2; slice++) {
        for (unsigned i = 0; i < 64; i++) colors[i] = want[slice];
        [texture replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:slice withBytes:colors bytesPerRow:32 bytesPerImage:256];
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit generateMipmapsForTexture:texture];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return 2;
    const MTLRegion pixel = MTLRegionMake2D(0, 0, 1, 1);
    for (NSUInteger slice = 0; slice < 2; slice++) for (NSUInteger level = 0; level < 4; level++) {
        uint32_t word = 0;
        [texture getBytes:&word bytesPerRow:4 bytesPerImage:4 fromRegion:pixel mipmapLevel:level slice:slice];
        if (word != want[slice]) return 3;
    }
    id<MTLTexture> view = [texture newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureType2D
                                                        levels:NSMakeRange(1, 2) slices:NSMakeRange(1, 1)];
    if (!view || view.width != 4 || view.height != 4 || view.mipmapLevelCount != 2 || view.arrayLength != 1) return 4;
    id<MTLTexture> nested = [view newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureType2D
                                                        levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
    uint32_t nestedPixel = 0;
    [nested getBytes:&nestedPixel bytesPerRow:4 fromRegion:pixel mipmapLevel:0];
    if (!nested || nestedPixel != want[1]) return 5;
    commands = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].level = 1;
    pass.colorAttachments[0].slice = 1;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
    if (!render) return 6;
    [render endEncoding];
    id<MTLBuffer> result = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
    blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1)
                  toBuffer:result destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    uint32_t untouched = 0;
    [texture getBytes:&untouched bytesPerRow:4 bytesPerImage:4 fromRegion:pixel mipmapLevel:1 slice:0];
    if (commands.status != MTLCommandBufferStatusCompleted || !result || *(const uint32_t *)result.contents != 0xff0000ff || untouched != want[0]) return 7;
    desc.textureType = MTLTextureType3D;
    desc.arrayLength = 1;
    desc.depth = 1;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> volume = [device newTextureWithDescriptor:desc];
    id<MTLTexture> volumeMips = [volume newTextureViewWithPixelFormat:desc.pixelFormat textureType:MTLTextureType3D
                                                              levels:NSMakeRange(1, 3) slices:NSMakeRange(0, 1)];
    if (!volume || !volumeMips || volumeMips.textureType != MTLTextureType3D || volumeMips.depth != 1) return 8;
    [volume replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 1) mipmapLevel:0 slice:0 withBytes:colors bytesPerRow:32 bytesPerImage:256];
    commands = [queue commandBuffer];
    blit = [commands blitCommandEncoder];
    [blit generateMipmapsForTexture:volume];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    uint32_t voxel = 0;
    [volumeMips getBytes:&voxel bytesPerRow:4 bytesPerImage:4 fromRegion:MTLRegionMake3D(0, 0, 0, 1, 1, 1) mipmapLevel:2 slice:0];
    if (commands.status != MTLCommandBufferStatusCompleted || voxel != want[1]) return 9;
    puts("Metal texture arrays, 4 mip levels, nested views, isolated attachment slice and depth-one 3D images passed");
    return 0;
}

static int cubeTextureTest(id<MTLDevice> device) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm size:4 mipmapped:YES];
    id<MTLTexture> cube = [device newTextureWithDescriptor:desc];
    if (!cube || cube.textureType != MTLTextureTypeCube || cube.arrayLength != 1) return 1;
    desc.textureType = MTLTextureTypeCubeArray;
    desc.arrayLength = 2;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    id<MTLTexture> cubes = [device newTextureWithDescriptor:desc];
    if (!cubes || cubes.arrayLength != 2 || cubes.mipmapLevelCount != 3) return 2;
    for (NSUInteger slice = 0; slice < 12; slice++) {
        uint32_t colors[16];
        for (unsigned i = 0; i < 16; i++) colors[i] = 0xff008000 | (uint32_t)(slice + 1);
        [cubes replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:slice withBytes:colors bytesPerRow:16 bytesPerImage:64];
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit generateMipmapsForTexture:cubes];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return 3;
    id<MTLTexture> second = [cubes newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm textureType:MTLTextureTypeCube
                                                           levels:NSMakeRange(1, 2) slices:NSMakeRange(6, 6)];
    if (!second || second.arrayLength != 1 || second.width != 2 || second.parentRelativeSlice != 6) return 4;
    const MTLRegion pixel = MTLRegionMake2D(0, 0, 1, 1);
    for (NSUInteger face = 0; face < 6; face++) {
        uint32_t word = 0;
        [second getBytes:&word bytesPerRow:4 bytesPerImage:4 fromRegion:pixel mipmapLevel:1 slice:face];
        if (word != (0xff008000 | (uint32_t)(face + 7))) return 5;
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.renderTargetArrayLength = 3;
    pass.colorAttachments[0].texture = cubes;
    pass.colorAttachments[0].level = 1;
    pass.colorAttachments[0].slice = 7;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
    if (!render) return 6;
    [render endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return 7;
    for (NSUInteger slice = 0; slice < 12; slice++) {
        uint32_t word = 0;
        [cubes getBytes:&word bytesPerRow:4 bytesPerImage:4 fromRegion:pixel mipmapLevel:1 slice:slice];
        if (word != (slice >= 7 && slice < 10 ? 0xffff0000 : 0xff008000 | (uint32_t)(slice + 1))) return 8;
    }
    id<MTLTexture> copy = [device newTextureWithDescriptor:desc];
    if (!copy) return 9;
    commands = [queue commandBuffer];
    blit = [commands blitCommandEncoder];
    [blit copyFromTexture:cubes toTexture:copy];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return 10;
    for (NSUInteger slice = 0; slice < 12; slice++) {
        uint32_t word = 0;
        [copy getBytes:&word bytesPerRow:4 bytesPerImage:4 fromRegion:pixel mipmapLevel:2 slice:slice];
        if (word != (0xff008000 | (uint32_t)(slice + 1))) return 11;
    }
    puts("Metal cube-array mipmaps, cube views, whole-array copies and isolated clear of three layers passed");
    return 0;
}

static BOOL heapAliasTransfer(id<MTLCommandQueue> queue, id<MTLBuffer> heapBuffer, id<MTLBuffer> output,
                              id<MTLSharedEvent> event, uint64_t signal, uint8_t value) {
    enum { bytes = 64, guard = 4 };
    if (!queue || !heapBuffer || !output.contents || output.length != bytes + 2 * guard || !event) return NO;
    memset(output.contents, 0xa5, output.length);
    id<MTLCommandBuffer> command = [queue commandBuffer];
    if (signal > 1) [command encodeWaitForEvent:event value:signal - 1];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    if (!blit) return NO;
    [blit fillBuffer:heapBuffer range:NSMakeRange(0, bytes) value:value];
    [blit copyFromBuffer:heapBuffer sourceOffset:0 toBuffer:output destinationOffset:guard size:bytes];
    [blit endEncoding];
    [command encodeSignalEvent:event value:signal];
    [command commit];
    if (![event waitUntilSignaledValue:signal timeoutMS:3000]) return NO;
    const uint8_t *readback = output.contents;
    BOOL exact = YES;
    for (NSUInteger i = 0; i < output.length; i++) {
        if (readback[i] != (i >= guard && i < guard + bytes ? value : 0xa5)) exact = NO;
    }
    [command waitUntilCompleted];
    return exact && command.status == MTLCommandBufferStatusCompleted;
}

static int heapTest(id<MTLDevice> device) {
    MTLHeapDescriptor *config = [MTLHeapDescriptor new];
    config.size = 2 * 1024 * 1024;
    config.storageMode = MTLStorageModePrivate;
    MTLTextureDescriptor *texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
    texDesc.storageMode = MTLStorageModePrivate;
    texDesc.usage = MTLTextureUsageRenderTarget;
    const MTLSizeAndAlign textureLayout = [device heapTextureSizeAndAlignWithDescriptor:texDesc];
    const MTLSizeAndAlign bufferLayout = [device heapBufferSizeAndAlignWithLength:1024 options:MTLResourceStorageModePrivate];
    if (!textureLayout.size || !textureLayout.align || !bufferLayout.size || !bufferLayout.align) return 1;
    id<MTLHeap> heap = [device newHeapWithDescriptor:config];
    SEL protection = sel_registerName("protectionOptions");
    if (![heap respondsToSelector:protection] || ((NSUInteger (*)(id, SEL))objc_msgSend)(heap, protection) != 0) return 8;
    SEL setProtection = sel_registerName("setProtectionOptions:");
    if ([config respondsToSelector:setProtection]) {
        MTLHeapDescriptor *protectedConfig = [config copy];
        ((void (*)(id, SEL, NSUInteger))objc_msgSend)(protectedConfig, setProtection, 1);
        if (((NSUInteger (*)(id, SEL))objc_msgSend)(protectedConfig, protection) != 1 ||
            [device newHeapWithDescriptor:protectedConfig]) return 9;
    }
    id<MTLBuffer> buffer = [heap newBufferWithLength:1024 options:MTLResourceStorageModePrivate];
    id<MTLTexture> texture = [heap newTextureWithDescriptor:texDesc];
    if (!heap || !buffer || !texture || buffer.heap != heap || texture.heap != heap || buffer.contents ||
        heap.usedSize != bufferLayout.size + textureLayout.size || texture.heapOffset == buffer.heapOffset) return 2;
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 1, 0, 1);
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder endEncoding];
    id<MTLBuffer> output = [device newBufferWithLength:4 options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1)
                 toBuffer:output destinationOffset:0 destinationBytesPerRow:4 destinationBytesPerImage:4];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (!encoder || !blit || !output || commands.status != MTLCommandBufferStatusCompleted || *(uint32_t *)output.contents != 0xff00ff00) return 3;
    id<MTLBuffer> aliasOutput = [device newBufferWithLength:72 options:MTLResourceStorageModeShared];
    id<MTLSharedEvent> aliasEvent = [device newSharedEvent];
    if (!heapAliasTransfer([device newCommandQueue], buffer, aliasOutput, aliasEvent, 1, 0x37)) return 10;
    const NSUInteger priorOffset = buffer.heapOffset;
    [buffer makeAliasable];
    if (!buffer.isAliasable || heap.usedSize != textureLayout.size) return 4;
    id<MTLBuffer> replacement = [heap newBufferWithLength:1024 options:MTLResourceStorageModePrivate];
    if (!replacement || replacement.heapOffset != priorOffset) return 5;
    if (!heapAliasTransfer([device newCommandQueue], replacement, aliasOutput, aliasEvent, 2, 0xc9)) return 11;
    config.type = MTLHeapTypePlacement;
    id<MTLHeap> placed = [device newHeapWithDescriptor:config];
    id<MTLTexture> t0 = [placed newTextureWithDescriptor:texDesc offset:0];
    const NSUInteger bufferOffset = (textureLayout.size + bufferLayout.align - 1) & ~(bufferLayout.align - 1);
    id<MTLBuffer> b1 = [placed newBufferWithLength:1024 options:MTLResourceStorageModePrivate offset:bufferOffset];
    id<MTLBuffer> occupied = [placed newBufferWithLength:1024 options:MTLResourceStorageModePrivate offset:0];
    if (!t0 || !b1 || occupied || b1.heapOffset != bufferOffset) return 6;
    config.type = MTLHeapTypeAutomatic;
    config.storageMode = MTLStorageModeShared;
    id<MTLHeap> shared = [device newHeapWithDescriptor:config];
    id<MTLBuffer> sharedBuffer = [shared newBufferWithLength:1024 options:MTLResourceStorageModeShared];
    if (!sharedBuffer.contents || sharedBuffer.heap != shared || sharedBuffer.storageMode != MTLStorageModeShared) return 7;
    printf("Metal heap placed buffer and texture at distinct offsets, rendered a pixel, and reused %lu bytes with exact cross-queue readback\n",
        (unsigned long)bufferLayout.size);
    return 0;
}

static int fcUndeclaredTest(id<MTLDevice> device) {
    // The ANGLE WebGL shape: one MTLFunctionConstantValues that names every constant of the program, handed to the
    // vertex and the fragment function alike, while each stage's module declares only the constants that stage uses.
    // A constant the function does not declare must be ignored, and a declared one must still take its by-name value.
    id<MTLDevice> d = (id<MTLDevice>)device;
    int fails = 0;
    NSError *e = nil;
    id<MTLLibrary> vlib = [d newLibraryWithSource:
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "constant bool RNRasterizerDisabled [[function_constant(0)]];\n"
         "struct VOut { float4 position [[position]]; float4 color; };\n"
         "vertex VOut main0(uint vid [[vertex_id]], constant float4 *pos [[buffer(0)]]) {\n"
         "    VOut o;\n"
         "    float4 p = pos[vid];\n"
         "    if (RNRasterizerDisabled) p = float4(-2.0, -2.0, 0.0, 1.0);\n"
         "    o.position = p;\n"
         "    o.color = float4(0.0, 1.0, 0.0, 1.0);\n"
         "    return o;\n"
         "}\n" options:nil error:&e];
    if (!vlib) { printf("vertex library: %s\n", e ? e.localizedDescription.UTF8String : "nil"); return 100; }
    id<MTLLibrary> flib = [d newLibraryWithSource:
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "constant bool RNEmulateAlphaToCoverage [[function_constant(0)]];\n"
         "struct VOut { float4 position [[position]]; float4 color; };\n"
         "fragment float4 main0(VOut in [[stage_in]]) {\n"
         "    return RNEmulateAlphaToCoverage ? float4(1.0, 0.0, 0.0, 1.0) : float4(0.0, 1.0, 0.0, 1.0);\n"
         "}\n" options:nil error:&e];
    if (!flib) { printf("fragment library: %s\n", e ? e.localizedDescription.UTF8String : "nil"); return 101; }
    id<MTLCommandQueue> q = [d newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    const float pos[3][4] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
    // case: the value of RNRasterizerDisabled, the value of RNEmulateAlphaToCoverage, and the pixel the draw must leave (0 red, 1 green, 2 blue)
    const struct { bool raster, alpha; int want; const char *name; } cases[] = {
        {false, false, 1, "both constants false: the triangle is green"},
        {true,  false, 2, "RNRasterizerDisabled moves the triangle off-screen: the clear stays blue"},
        {false, true,  0, "RNEmulateAlphaToCoverage makes the fragment red"},
    };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
        [cv setConstantValue:&cases[c].raster type:MTLDataTypeBool withName:@"RNRasterizerDisabled"];
        [cv setConstantValue:&cases[c].alpha type:MTLDataTypeBool withName:@"RNEmulateAlphaToCoverage"];
        e = nil;
        id<MTLFunction> vf = [vlib newFunctionWithName:@"main0" constantValues:cv error:&e];
        id<MTLFunction> ff = vf ? [flib newFunctionWithName:@"main0" constantValues:cv error:&e] : nil;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vf;
        pd.fragmentFunction = ff;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rps = (vf && ff) ? [d newRenderPipelineStateWithDescriptor:pd error:&e] : nil;
        printf("case %u %s: functions %p/%p, pipeline %p, error: %s\n", c, cases[c].name,
               (__bridge void *)vf, (__bridge void *)ff, (__bridge void *)rps, e ? e.localizedDescription.UTF8String : "none");
        if (!rps) { printf("  FAIL: %s\n", cases[c].name); fails++; continue; }
        id<MTLTexture> target = [d newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = target;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        if (!enc) { printf("  FAIL: %s (no encoder)\n", cases[c].name); fails++; continue; }
        [enc setRenderPipelineState:rps];
        [enc setVertexBytes:pos length:sizeof(pos) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t px[16 * 16 * 4];
        [target getBytes:px bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
        const uint8_t *a = px + (8 * 16 + 8) * 4;
        const int got = a[0] > 180 && a[1] < 70 && a[2] < 70 ? 0 : a[1] > 180 && a[0] < 70 && a[2] < 70 ? 1 : a[2] > 180 && a[0] < 70 && a[1] < 70 ? 2 : -1;
        printf("  pixel %u %u %u %u (want channel %d), status %ld: %s\n", a[0], a[1], a[2], a[3], cases[c].want, (long)cb.status,
               got == cases[c].want && cb.status == MTLCommandBufferStatusCompleted ? "PASS" : "FAIL");
        if (got != cases[c].want || cb.status != MTLCommandBufferStatusCompleted) fails++;
    }
    printf("function constant checks: %s\n", fails ? "FAIL" : "PASS");
    return fails;
}

// The sparse attachment fixture of the fluidity SDF pass: the fragment writes only its color slot 1 (slot 0 is absent), and the pass is
// checked for the valid pair (BGRA8 in slot 1) and for a deliberately incompatible sRGB slot 1, which Metal's own validation refuses.
// The vertices cover the target with identity projection and zero uniforms, and the UV is 0.5, 0.5, so the fragment is opaque green.
static int simSdfPixels(id<MTLDevice> d, id<MTLFunction> vs, const char *fragmentPath) {
    if (![vs.name isEqualToString:@"fluidity::sdfVertexShader"]) return 31;
    NSData *data = [NSData dataWithContentsOfFile:@(fragmentPath)];
    if (!data.length) return 30;
    dispatch_data_t dd = dispatch_data_create(data.bytes, data.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> lib = [d newLibraryWithData:dd error:&error];
    id<MTLFunction> fs = [lib newFunctionWithName:@"fluidity::sdfFragmentShader"];
    if (!lib || error || !fs) return 30;
    id<MTLCommandQueue> q = [d newCommandQueue];
    const float vertices[3][4] = {{-.5f, -.5f, .5f, .5f}, {1.5f, -.5f, .5f, .5f}, {-.5f, 1.5f, .5f, .5f}};
    const float matrix[16] = {[0] = 1, [5] = 1, [10] = 1, [15] = 1};
    const uint32_t uniforms[7] = {0};
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.colorAttachments[1].pixelFormat = MTLPixelFormatBGRA8Unorm;
    error = nil;
    id<MTLRenderPipelineState> pso = [d newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!q || !pso || error) {
        fprintf(stderr, "SDF pipeline: %s\n", error.localizedDescription.UTF8String ?: "unavailable");
        return 32;
    }
    for (int trial = 0; trial < 2; trial++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:trial ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm
                                                                                       width:8 height:8 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> out = [d newTextureWithDescriptor:td];
        if (!out) return 34;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        MTLRenderPassColorAttachmentDescriptor *a = pass.colorAttachments[1];
        a.texture = out;
        a.loadAction = MTLLoadActionClear;
        a.storeAction = MTLStoreActionStore;
        a.clearColor = MTLClearColorMake(0, 0, 1, 1);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (!cb || !enc) return 34;
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:vertices length:sizeof vertices atIndex:0];
        [enc setVertexBytes:matrix length:sizeof matrix atIndex:1];
        [enc setVertexBytes:uniforms length:sizeof uniforms atIndex:2];
        [enc setFragmentBytes:uniforms length:sizeof uniforms atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (trial) {
            NSString *reason = cb.error.localizedDescription;
            printf("SDF mismatched pass: %s\n", reason.UTF8String ?: "no error");
            if (cb.status != MTLCommandBufferStatusError || ![reason containsString:@"draw 0 color 1 pipeline/pass format 44/50"]) return 36;
        } else {
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
                fprintf(stderr, "SDF draw: %s\n", cb.error.localizedDescription.UTF8String ?: "incomplete");
                return 35;
            }
            uint8_t bytes[64][4] = {{0}};
            const uint8_t green[4] = {0, 255, 0, 255};
            [out getBytes:bytes bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
            unsigned bad = 0;
            for (unsigned i = 0; i < 64; i++) bad += memcmp(bytes[i], green, 4) != 0;
            printf("SDF slot 1: %u of 64 pixels differ from green\n", bad);
            if (bad) return 36;
        }
    }
    return 0;
}

// The wallpaper blur of the iOS simulator (VariableBlurrer::downsample) writes a BGRA8Unorm_sRGB texture, a format Vulkan cannot bind as a storage image. A uniform source must
// come out as the same colour in the texels the kernel wrote (the write is linear and the texture encodes it), and the texels it did not write must keep their bytes.
static int simSrgbBlur(id<MTLDevice> d, id<MTLComputePipelineState> pso) {
    MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:8 height:8 mipmapped:NO];
    sd.storageMode = MTLStorageModeShared;
    sd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    // The kernel takes the target as fifteen storage levels; a device without null descriptors (SwiftShader) needs a texture that has them all: 16384 x 8 does.
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:16384 height:8 mipmapped:YES];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> src = [d newTextureWithDescriptor:sd], dst = [d newTextureWithDescriptor:td];
    id<MTLCommandQueue> q = [d newCommandQueue];
    if (!src || !dst || !q) return 34;
    const uint8_t colour[4] = {10, 128, 200, 255}, sentinel[4] = {50, 60, 70, 255};
    uint8_t in[8 * 8][4], out[4 * 4][4];
    for (unsigned i = 0; i < 64; i++) memcpy(in[i], colour, 4);
    for (unsigned i = 0; i < 16; i++) memcpy(out[i], sentinel, 4);
    [src replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:in bytesPerRow:32];
    [dst replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:out bytesPerRow:16];
    [dst replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 withBytes:out bytesPerRow:16];
    const int16_t lods[2] = {0, 0};
    unsigned bad = 0, kept = 0;
    for (int round = 0; round < 2; round++) {                       // twice: the second dispatch reuses the stand-in of the first
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!cb || !enc) return 34;
        [enc setComputePipelineState:pso];
        [enc setTexture:src atIndex:0];
        [enc setTexture:dst atIndex:1];
        [enc setBytes:lods length:sizeof lods atIndex:0];
        [enc dispatchThreads:MTLSizeMake(2, 4, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
            fprintf(stderr, "sRGB blur dispatch status %ld: %s\n", (long)cb.status, cb.error.localizedDescription.UTF8String ?: "no error");
            return 35;
        }
        memset(out, 0, sizeof out);
        [dst getBytes:out bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
        bad = kept = 0;
        for (unsigned y = 0; y < 4; y++)
            for (unsigned x = 0; x < 4; x++) {
                const uint8_t *px = out[y * 4 + x];
                if (x < 2) {
                    int off = 0;
                    for (int c = 0; c < 4; c++) off |= abs((int)px[c] - (int)colour[c]) > 1;
                    if (off) { if (!bad) fprintf(stderr, "(%u,%u) got %u,%u,%u,%u want %u,%u,%u,%u\n", x, y, px[0], px[1], px[2], px[3], colour[0], colour[1], colour[2], colour[3]); bad++; }
                } else if (memcmp(px, sentinel, 4)) { if (!kept) fprintf(stderr, "(%u,%u) changed to %u,%u,%u,%u\n", x, y, px[0], px[1], px[2], px[3]); kept++; }
            }
        uint8_t next[4 * 4][4];
        memset(next, 0, sizeof next);
        [dst getBytes:next bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1];
        unsigned level1 = 0;
        for (unsigned i = 0; i < 16; i++) level1 += memcmp(next[i], sentinel, 4) != 0;
        uint64_t (*standIns)(void) = dlsym(RTLD_DEFAULT, "rn_vk_store_proxies_made");
        printf("sRGB blur round %d: %u of 8 written texels off, %u of 8 untouched texels changed, %u of 16 texels of level 1 changed, stand-ins made %lld\n", round, bad, kept, level1,
               standIns ? (long long)standIns() : -1LL);
        if (bad || kept || level1) return 36;
    }
    return 0;
}

// Dispatches the astc kernel over an ASTC fixture of two blocks (a void-extent RGBA block and a luminance block) with guard blocks
// beyond them, and compares the decoded texels with the oracle: void extent, luminance alternating in x, and the guard.
static int simAstcPixels(id<MTLDevice> d, id<MTLComputePipelineState> pso) {
    // ASTC LDR: a void-extent RGBA block, then a normal 4x4 single-partition luminance block with 2-bit weights alternating min/max in x.
    const uint32_t blocks[8] = {0xfffffdfc, 0xffffffff, 0x1111ffff, 0xffff8888, 0xfe000042, 1, 0, 0x33333333};
    const uint32_t params[14] = {[0] = 8, [1] = 4, [2] = 32, [3] = 48, [12] = 4, [13] = 4};
    // No per-partition lookup needed for these single-partition inputs; bind separate zero table buffers (>=16 bytes each) regardless.
    uint32_t zeros[4] = {0};
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:12 height:8 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [d newTextureWithDescriptor:td];
    id<MTLCommandQueue> q = [d newCommandQueue];
    id<MTLCommandBuffer> cb = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    if (!tex || !q || !cb || !enc) return 34;
    uint8_t pixels[8][12][4];
    memset(pixels, 0x5a, sizeof pixels);
    MTLRegion area = MTLRegionMake2D(0, 0, 12, 8);
    [tex replaceRegion:area mipmapLevel:0 withBytes:pixels bytesPerRow:48];
    [enc setComputePipelineState:pso];
    [enc setBytes:blocks length:sizeof blocks atIndex:0];
    [enc setBytes:zeros length:sizeof zeros atIndex:1];
    [enc setBytes:params length:sizeof params atIndex:2];
    [enc setBytes:zeros length:sizeof zeros atIndex:3];
    [enc setTexture:tex atIndex:0];
    [enc dispatchThreads:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        fprintf(stderr, "ASTC dispatch status %ld: %s\n", (long)cb.status, cb.error.localizedDescription.UTF8String ?: "no error");
        return 35;
    }
    memset(pixels, 0, sizeof pixels);
    [tex getBytes:pixels bytesPerRow:48 fromRegion:area mipmapLevel:0];
    unsigned bad[3] = {0};
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 12; x++) {
            unsigned cls = y >= 4 || x >= 8 ? 2 : x >= 4 ? 1 : 0;
            uint8_t l = (x & 1) ? 255 : 0;
            const uint8_t want[3][4] = {{255, 17, 136, 255}, {l, l, l, 255}, {90, 90, 90, 90}};
            if (memcmp(pixels[y][x], want[cls], 4)) {
                if (!bad[cls])
                    fprintf(stderr, "(%u,%u) got %u,%u,%u,%u want %u,%u,%u,%u\n", x, y, pixels[y][x][0], pixels[y][x][1], pixels[y][x][2], pixels[y][x][3],
                            want[cls][0], want[cls][1], want[cls][2], want[cls][3]);
                bad[cls]++;
            }
        }
    printf("ASTC differing pixels: void %u/16, luminance %u/16, guard %u/64\n", bad[0], bad[1], bad[2]);
    return (bad[0] || bad[1] || bad[2]) ? 36 : 0;
}

#if __has_include(<Metal/MTL4CommandQueue.h>)
API_AVAILABLE(macos(26.0))
static int metal4TransferTest(id<MTLDevice> device) {
    if ([device supportsFamily:MTLGPUFamilyMetal4]) {
        fprintf(stderr, "Experimental transfers must not advertise the Metal 4 family\n");
        return 1;
    }
    id<MTL4CommandQueue> producer = [device newMTL4CommandQueue];
    id<MTL4CommandQueue> consumer = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> commands = [device newCommandBuffer];
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLBuffer> scratch = [device newBufferWithLength:128 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> result = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    if (!producer || !consumer || !allocator || !commands || !event || !scratch || !result.contents) {
        fprintf(stderr, "Metal 4 transfer test requires the opted-in Navi 33 plug-in and RADV\n");
        return 1;
    }
    memset(result.contents, 0x31, result.length);
    [commands beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> enc = [commands computeCommandEncoder];
    [enc fillBuffer:scratch range:NSMakeRange(16, 64) value:0xa5];
    [enc endEncoding];
    [commands endCommandBuffer];
    [producer commit:&commands count:1];

    // Re-record the same command buffer before the first submission retires.
    [commands beginCommandBufferWithAllocator:allocator];
    enc = [commands computeCommandEncoder];
    [enc copyFromBuffer:scratch sourceOffset:16 toBuffer:result destinationOffset:32 size:64];
    [enc endEncoding];
    [commands endCommandBuffer];
    [consumer waitForEvent:event value:1];
    [consumer commit:&commands count:1];
    [consumer signalEvent:event value:2];
    [producer signalEvent:event value:1];
    if (![event waitUntilSignaledValue:2 timeoutMS:15000]) {
        fprintf(stderr, "Metal 4 transfer submission did not retire\n");
        return 1;
    }
    [allocator reset];
    const uint8_t *bytes = result.contents;
    for (NSUInteger i = 0; i < result.length; i++) {
        if (bytes[i] != (i >= 32 && i < 96 ? 0xa5 : 0x31)) {
            fprintf(stderr, "Metal 4 transfer mismatch at byte %lu\n", (unsigned long)i);
            return 1;
        }
    }
    puts("Metal 4 private buffer fill, cross-queue copy and 256-byte readback: PASS");
    return 0;
}

API_AVAILABLE(macos(26.0))
static int metal4TextureBlitTest(id<MTLDevice> device) {
    const NSUInteger pitch = 256, offset = 32;
    const uint8_t color[4] = {19, 87, 139, 255};
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> commands = [device newCommandBuffer];
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLBuffer> upload = [device newBufferWithLength:pitch * 8 options:MTLResourceStorageModeShared];
    id<MTLBuffer> readback = [device newBufferWithLength:offset + pitch * 4 + 32 options:MTLResourceStorageModeShared];
    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                          width:8 height:8 mipmapped:YES];
    descriptor.mipmapLevelCount = 2;
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> source = [device newTextureWithDescriptor:descriptor];
    id<MTLTexture> destination = [device newTextureWithDescriptor:descriptor];
    if (!queue || !allocator || !commands || !event || !upload.contents || !readback.contents || !source || !destination) {
        fprintf(stderr, "Metal 4 texture blit could not allocate its test resources\n");
        return 1;
    }
    uint8_t *input = upload.contents, *output = readback.contents;
    for (NSUInteger y = 0; y < 8; y++)
        for (NSUInteger x = 0; x < 8; x++)
            memcpy(input + y * pitch + x * 4, color, sizeof(color));
    memset(output, 0xcb, readback.length);

    [commands beginCommandBufferWithAllocator:allocator];
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    const MTLOrigin origin = MTLOriginMake(0, 0, 0);
    [encoder copyFromBuffer:upload sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch * 8
                 sourceSize:MTLSizeMake(8, 8, 1) toTexture:source destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
    [encoder generateMipmapsForTexture:source];
    [encoder copyFromTexture:source toTexture:destination];
    [encoder copyFromTexture:destination sourceSlice:0 sourceLevel:1 sourceOrigin:origin sourceSize:MTLSizeMake(4, 4, 1)
                     toBuffer:readback destinationOffset:offset destinationBytesPerRow:pitch destinationBytesPerImage:pitch * 4];
    [encoder endEncoding];
    [commands endCommandBuffer];
    [queue commit:&commands count:1];
    [queue signalEvent:event value:1];
    if (![event waitUntilSignaledValue:1 timeoutMS:15000]) {
        fprintf(stderr, "Metal 4 texture blit did not retire\n");
        return 1;
    }
    [allocator reset];
    for (NSUInteger i = 0; i < readback.length; i++) {
        const NSUInteger within = i >= offset ? i - offset : readback.length;
        const NSUInteger column = within % pitch;
        const uint8_t expected = within < pitch * 4 && column < 16 ? color[column % 4] : 0xcb;
        if (output[i] != expected) {
            fprintf(stderr, "Metal 4 texture blit mismatch at byte %lu\n", (unsigned long)i);
            return 1;
        }
    }
    puts("Metal 4 texture upload, mip generation, texture copy and padded readback: PASS");
    return 0;
}

API_AVAILABLE(macos(26.0))
static int metal4ComputeTest(id<MTLDevice> device) {
    NSError *error = nil;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    MTL4LibraryDescriptor *source = [MTL4LibraryDescriptor new];
    source.source = @"#include <metal_stdlib>\n"
                    "using namespace metal;\n"
                    "kernel void transform(const device uint *src [[buffer(0)]], device uint *dst [[buffer(1)]], "
                    "uint i [[thread_position_in_grid]]) { dst[i] = src[i] * 3u + i; }";
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:source error:&error];
    MTL4LibraryFunctionDescriptor *function = [MTL4LibraryFunctionDescriptor new];
    function.library = library;
    function.name = @"transform";
    MTL4ComputePipelineDescriptor *descriptor = [MTL4ComputePipelineDescriptor new];
    descriptor.computeFunctionDescriptor = function;
    descriptor.requiredThreadsPerThreadgroup = MTLSizeMake(8, 1, 1);
    descriptor.options = [MTL4PipelineOptions new];
    descriptor.options.shaderReflection = MTL4ShaderReflectionBindingInfo;
    id<MTLComputePipelineState> pipeline = library ?
        [compiler newComputePipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error] : nil;
    if (!pipeline) {
        fprintf(stderr, "Metal 4 compute pipeline: %s\n", error.localizedDescription.UTF8String ?: "no compiler or library");
        return 1;
    }
    const MTLSize required = pipeline.requiredThreadsPerThreadgroup;
    unsigned buffers = 0;
    for (id<MTLBinding> binding in pipeline.reflection.bindings)
        if (binding.type == MTLBindingTypeBuffer && binding.index < 2) buffers |= 1u << binding.index;
    if (required.width != 8 || required.height != 1 || required.depth != 1 || buffers != 3) {
        fprintf(stderr, "Metal 4 compute pipeline did not report its threadgroup shape and buffer bindings\n");
        return 1;
    }

    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> commands = [device newCommandBuffer];
    id<MTLSharedEvent> event = [device newSharedEvent];
    MTL4ArgumentTableDescriptor *tableDescriptor = [MTL4ArgumentTableDescriptor new];
    tableDescriptor.maxBufferBindCount = 2;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:tableDescriptor error:&error];
    id<MTLResidencySet> residency = [device newResidencySetWithDescriptor:[MTLResidencySetDescriptor new] error:&error];
    id<MTLBuffer> input = [device newBufferWithLength:512 options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [device newBufferWithLength:768 options:MTLResourceStorageModeShared];
    if (!queue || !allocator || !commands || !event || !table || !residency || !input.contents || !output.contents ||
        !input.gpuAddress || !output.gpuAddress) {
        fprintf(stderr, "Metal 4 compute setup: %s\n", error.localizedDescription.UTF8String ?: "missing buffer address or queue");
        return 1;
    }
    uint32_t *in = input.contents, *out = output.contents;
    for (unsigned i = 0; i < 16; i++) in[64 + i] = i + 7;
    for (unsigned i = 0; i < 192; i++) out[i] = 0xdeadbeef;
    [residency addAllocation:input];
    [residency addAllocation:output];
    [residency commit];
    [commands beginCommandBufferWithAllocator:allocator];
    [commands useResidencySet:residency];
    id<MTL4ComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setArgumentTable:table];
    [table setAddress:input.gpuAddress + 256 atIndex:0];
    [table setAddress:output.gpuAddress + 256 atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:required];
    [encoder barrierAfterEncoderStages:MTLStageDispatch beforeEncoderStages:MTLStageDispatch visibilityOptions:MTL4VisibilityOptionDevice];
    [table setAddress:output.gpuAddress + 512 atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:required];
    [encoder endEncoding];
    [commands endCommandBuffer];
    [queue commit:&commands count:1];
    [queue signalEvent:event value:1];
    if (![event waitUntilSignaledValue:1 timeoutMS:15000]) {
        fprintf(stderr, "Metal 4 compute submission did not retire\n");
        return 1;
    }
    [allocator reset];
    for (unsigned i = 0; i < 192; i++) {
        const unsigned slot = i % 64;
        const uint32_t expected = i >= 64 && slot < 16 ? (slot + 7) * 3 + slot : 0xdeadbeef;
        if (out[i] != expected) {
            fprintf(stderr, "Metal 4 compute mismatch at word %u: %08x != %08x\n", i, out[i], expected);
            return 1;
        }
    }
    puts("Metal 4 compiler, buffer argument snapshots, and compute readback: PASS");
    return 0;
}

API_AVAILABLE(macos(26.0))
static int metal4RenderTest(id<MTLDevice> device, BOOL testDepthStencil, BOOL testIndirect) {
    NSError *error = nil;
    id<MTL4Compiler> compiler = [device newCompilerWithDescriptor:[MTL4CompilerDescriptor new] error:&error];
    MTL4LibraryDescriptor *source = [MTL4LibraryDescriptor new];
    source.source = @"#include <metal_stdlib>\n"
                    "using namespace metal;\n"
                    "vertex float4 triangle(uint i [[vertex_id]]) { "
                    "const float2 points[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)}; "
                    "return float4(points[i], 0.25, 1); }\n"
                    "vertex float4 farther(uint i [[vertex_id]]) { "
                    "const float2 points[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)}; "
                    "return float4(points[i], 0.75, 1); }\n"
                    "fragment float4 color(texture2d<float> src [[texture(0)]], sampler sp [[sampler(0)]]) "
                    "{ return src.sample(sp, float2(0.5)); }\n"
                    "fragment float4 red() { return float4(1, 0, 0, 1); }";
    id<MTLLibrary> library = [compiler newLibraryWithDescriptor:source error:&error];
    MTL4LibraryFunctionDescriptor *vertex = [MTL4LibraryFunctionDescriptor new];
    MTL4LibraryFunctionDescriptor *fragment = [MTL4LibraryFunctionDescriptor new];
    vertex.library = fragment.library = library;
    vertex.name = @"triangle";
    fragment.name = @"color";
    MTL4RenderPipelineDescriptor *descriptor = [MTL4RenderPipelineDescriptor new];
    descriptor.vertexFunctionDescriptor = vertex;
    descriptor.fragmentFunctionDescriptor = fragment;
    descriptor.options = [MTL4PipelineOptions new];
    descriptor.options.shaderReflection = MTL4ShaderReflectionBindingInfo;
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pipeline = library ?
        [compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error] : nil;
    if (!pipeline) {
        fprintf(stderr, "Metal 4 render pipeline: %s\n", error.localizedDescription.UTF8String ?: "no compiler or library");
        return 1;
    }
    BOOL hasTexture = NO, hasSampler = NO;
    for (id<MTLBinding> binding in pipeline.reflection.fragmentBindings) {
        if (binding.index != 0) continue;
        hasTexture |= binding.type == MTLBindingTypeTexture;
        hasSampler |= binding.type == MTLBindingTypeSampler;
    }
    if (!hasTexture || !hasSampler) {
        fprintf(stderr, "Metal 4 render pipeline did not report its fragment texture and sampler bindings\n");
        return 1;
    }

    MTLTextureDescriptor *image = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:1 height:1 mipmapped:NO];
    image.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:image];
    image.width = image.height = 8;
    image.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [device newTextureWithDescriptor:image];
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    const uint8_t color[] = {17, 85, 170, 255};
    [tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:color bytesPerRow:4];

    MTL4ArgumentTableDescriptor *bindingDescriptor = [MTL4ArgumentTableDescriptor new];
    bindingDescriptor.maxTextureBindCount = bindingDescriptor.maxSamplerStateBindCount = 1;
    id<MTL4ArgumentTable> table = [device newArgumentTableWithDescriptor:bindingDescriptor error:&error];
    id<MTL4CommandQueue> queue = [device newMTL4CommandQueue];
    id<MTL4CommandAllocator> allocator = [device newCommandAllocator];
    id<MTL4CommandBuffer> commands = [device newCommandBuffer];
    id<MTLSharedEvent> event = [device newSharedEvent];
    const uint16_t indices[] = {0, 0, 2, 0, 1, 0, 0, 0};
    id<MTLBuffer> index = [device newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
    if (!target || !tex || !sampler || !table || !queue || !allocator || !commands || !event || !index.gpuAddress) {
        fprintf(stderr, "Metal 4 render resources: %s\n", error.localizedDescription.UTF8String ?: "allocation failed");
        return 1;
    }
    [table setTexture:tex.gpuResourceID atIndex:0];
    [table setSamplerState:sampler.gpuResourceID atIndex:0];
    MTL4RenderPassDescriptor *pass = [MTL4RenderPassDescriptor new];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderPipelineState> redPipeline = nil;
    id<MTLDepthStencilState> depthAndWriteStencil = nil, readStencil = nil;
    if (testDepthStencil) {
        vertex.name = @"farther";
        fragment.name = @"red";
        descriptor.vertexFunctionDescriptor = vertex;
        descriptor.fragmentFunctionDescriptor = fragment;
        redPipeline = [compiler newRenderPipelineStateWithDescriptor:descriptor compilerTaskOptions:nil error:&error];

        MTLTextureDescriptor *dsTexture = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                            width:8 height:8 mipmapped:NO];
        dsTexture.storageMode = MTLStorageModePrivate;
        dsTexture.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> depthStencil = [device newTextureWithDescriptor:dsTexture];

        MTLDepthStencilDescriptor *state = [MTLDepthStencilDescriptor new];
        MTLStencilDescriptor *stencil = [MTLStencilDescriptor new];
        stencil.stencilCompareFunction = MTLCompareFunctionAlways;
        stencil.depthStencilPassOperation = MTLStencilOperationReplace;
        state.frontFaceStencil = state.backFaceStencil = stencil;
        state.depthCompareFunction = MTLCompareFunctionLess;
        state.depthWriteEnabled = YES;
        depthAndWriteStencil = [device newDepthStencilStateWithDescriptor:state];
        stencil.stencilCompareFunction = MTLCompareFunctionEqual;
        stencil.depthStencilPassOperation = MTLStencilOperationKeep;
        state.frontFaceStencil = state.backFaceStencil = stencil;
        state.depthCompareFunction = MTLCompareFunctionAlways;
        state.depthWriteEnabled = NO;
        readStencil = [device newDepthStencilStateWithDescriptor:state];
        if (!redPipeline || !depthStencil || !depthAndWriteStencil || !readStencil) {
            fprintf(stderr, "Metal 4 depth/stencil setup: %s\n", error.localizedDescription.UTF8String ?: "allocation failed");
            return 1;
        }
        pass.depthAttachment.texture = pass.stencilAttachment.texture = depthStencil;
        pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
        pass.depthAttachment.clearDepth = 1.0;
        pass.stencilAttachment.clearStencil = 0;
    }
    [commands beginCommandBufferWithAllocator:allocator];
    id<MTLBuffer> indirect = nil;
    if (testIndirect) {
        struct {
            MTLDrawPrimitivesIndirectArguments nonindexed;
            MTLDrawIndexedPrimitivesIndirectArguments indexed;
        } args = {{3, 1, 0, 7}, {3, 1, 1, 0, 5}};
        id<MTLBuffer> upload = [device newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        indirect = [device newBufferWithLength:sizeof(args) + 16 options:MTLResourceStorageModePrivate];
        if (!upload || !indirect.gpuAddress) {
            fprintf(stderr, "Metal 4 indirect draw argument allocation failed\n");
            return 1;
        }
        id<MTL4ComputeCommandEncoder> blit = [commands computeCommandEncoder];
        [blit copyFromBuffer:upload sourceOffset:0 toBuffer:indirect destinationOffset:16 size:sizeof(args)];
        [blit endEncoding];
    }
    id<MTL4RenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    if (!encoder) {
        fprintf(stderr, "Metal 4 render encoder could not open the color pass\n");
        return 1;
    }
    [encoder setRenderPipelineState:pipeline];
    [encoder setArgumentTable:table atStages:MTLRenderStageFragment];
    if (testDepthStencil) {
        [encoder setDepthStencilState:depthAndWriteStencil];
        [encoder setStencilReferenceValue:1];
    }
    if (testIndirect) {
        [encoder setScissorRect:(MTLScissorRect){0, 0, 4, 8}];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:indirect.gpuAddress + 16];
        [encoder setScissorRect:(MTLScissorRect){4, 0, 4, 8}];
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16
            indexBuffer:index.gpuAddress + 2 indexBufferLength:8
            indirectBuffer:indirect.gpuAddress + 16 + sizeof(MTLDrawPrimitivesIndirectArguments)];
    } else {
        [encoder drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16
                           indexBuffer:index.gpuAddress + 4 indexBufferLength:6];
    }
    if (testDepthStencil) {
        [encoder setRenderPipelineState:redPipeline];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; // farther, rejected by depth
        [encoder setDepthStencilState:readStencil];
        [encoder setStencilReferenceValue:2];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; // rejected by stencil
        [encoder setScissorRect:(MTLScissorRect){4, 0, 4, 8}];
        [encoder setStencilReferenceValue:1];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; // accepted on the right half
    }
    [encoder endEncoding];
    [commands endCommandBuffer];
    [queue commit:&commands count:1];
    [queue signalEvent:event value:1];
    if (![event waitUntilSignaledValue:1 timeoutMS:15000]) {
        fprintf(stderr, "Metal 4 render submission did not retire\n");
        return 1;
    }
    [allocator reset];
    uint8_t pixels[64][4];
    [target getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    const uint8_t red[] = {255, 0, 0, 255};
    for (unsigned i = 0; i < 64; i++) {
        const uint8_t *expected = testDepthStencil && i % 8 >= 4 ? red : color;
        if (memcmp(pixels[i], expected, sizeof(color))) {
            fprintf(stderr, "Metal 4 color mismatch at pixel %u\n", i);
            return 1;
        }
    }
    puts(testDepthStencil ? "Metal 4 depth rejection and stencil rejection/acceptance readback: PASS" :
        testIndirect ? "Metal 4 indirect and indexed indirect draws from GPU-copied parameters: PASS" :
        "Metal 4 render pipeline, texture and sampler bindings, and indexed draw readback: PASS");
    return 0;
}
#endif

// --graphics-constants: no window, layer or presentation. Require real per-stage
// data, not a compiler-folded constant or a successful clear on a dead pipeline.
static uint32_t tableByte(unsigned i, unsigned seed) {
    uint32_t x = (i + seed) * 0x9e3779b9u;
    return 16 + ((x ^ (x >> 17) ^ (x >> 9)) % 224);
}

static int graphicsConstants(id<MTLDevice> device) {
    enum { W = 16, H = 16, N = 256 };
    const char *expected = getenv("RN_PERF_EXPECT_DEVICE");
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue || !expected || ![device.name containsString:@(expected)]) {
        fprintf(stderr, "unexpected device or unavailable queue: %s\n", device.name.UTF8String ?: "nil");
        return 2;
    }
    NSMutableString *source = [@"#include <metal_stdlib>\nusing namespace metal;\n" mutableCopy];
    for (unsigned s = 0; s < 2; ++s) {
        // Read a packed table by byte. A type-consistent array lookup can stay
        // in SPIR-V Private storage without ever exercising ConstantBlob.
        [source appendFormat:@"constant uint t%u[64] = {", s];
        for (unsigned i = 0; i < N; i += 4) {
            uint32_t word = 0;
            for (unsigned j = 0; j < 4; j++) word |= tableByte(i + j, s ? 73 : 19) << (8 * j);
            [source appendFormat:@"%uu,", word];
        }
        [source appendString:@"};\n"];
    }
    [source appendString:
        @"struct Out { float4 p [[position]]; float red; };\n"
         "vertex Out testVS(uint i [[vertex_id]], constant uint &v [[buffer(0)]]) {\n"
         "  float2 xy = float2(i == 1 ? 3.0 : -1.0, i == 2 ? 3.0 : -1.0);\n"
         "  constant uchar *bytes = reinterpret_cast<constant uchar *>(t0);\n"
         "  return {float4(xy, 0, 1), float(bytes[v & 255u])}; }\n"
         "fragment float4 testFS(Out a [[stage_in]], constant uint &f [[buffer(0)]]) {\n"
         "  constant uchar *bytes = reinterpret_cast<constant uchar *>(t1);\n"
         "  return float4(a.red, float(bytes[(f + uint(a.p.x)) & 255u]), float(f & 255u), 255.0) / 255.0; }\n"];
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
    if (!lib) { fprintf(stderr, "MSL: %s\n", err.localizedDescription.UTF8String ?: "nil"); return 3; }
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    pd.vertexFunction = [lib newFunctionWithName:@"testVS"];
    pd.fragmentFunction = [lib newFunctionWithName:@"testFS"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (!pd.vertexFunction || !pd.fragmentFunction) return 4;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:pd error:&err];
    if (!pso || err) { fprintf(stderr, "PSO: %s\n", err.localizedDescription.UTF8String ?: "nil"); return 5; }
    Ivar iv = class_getInstanceVariable(object_getClass(pso), "stageConstants");
    if (!iv || ivar_getOffset(iv) < 0 || (size_t)ivar_getOffset(iv) + 2 * sizeof(void *) > class_getInstanceSize(object_getClass(pso))) return 6;
    void *buffers[2] = {0};
    memcpy(buffers, (const char *)(__bridge const void *)pso + ivar_getOffset(iv), sizeof(buffers));
    printf("ConstantBlob VS=%s FS=%s distinct=%d\n", buffers[0] ? "yes" : "no", buffers[1] ? "yes" : "no", buffers[0] != buffers[1]);
    if (!buffers[0] || !buffers[1] || buffers[0] == buffers[1]) return 7;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    const uint32_t inputs[][2] = {{3, 9}, {182, 9}, {182, 249}, {3, 9}};
    for (unsigned round = 0; round < sizeof(inputs) / sizeof(inputs[0]); ++round) @autoreleasepool {
        uint32_t v = inputs[round][0], f = inputs[round][1];
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = target;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 1, 0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        if (!target || !cb) return 8;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) return 9;
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:&v length:sizeof(v) atIndex:0];
        [enc setFragmentBytes:&f length:sizeof(f) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
            fprintf(stderr, "submit status=%ld: %s\n", (long)cb.status, cb.error.localizedDescription.UTF8String ?: "nil");
            return 10;
        }
        uint8_t pixels[H][W][4] = {0};
        [target getBytes:pixels bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        unsigned bad = 0;
        for (unsigned y = 0; y < H; y++) for (unsigned x = 0; x < W; x++) {
            const uint8_t want[] = {tableByte(v, 19), tableByte((f + x) & 255, 73), f, 255};
            const uint8_t *got = pixels[y][x];
            if (memcmp(got, want, 4) && !bad++)
                fprintf(stderr, "(%u,%u) got %u,%u,%u,%u want %u,%u,%u,%u\n", x, y, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
        }
        printf("round %u v=%u f=%u status=%ld exact=%u/%u\n", round, v, f, (long)cb.status, W * H - bad, W * H);
        if (bad) return 11;
    }
    puts("Metal dual-stage ConstantBlob pixel readback PASS");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const BOOL constants = argc == 3 && !strcmp(argv[2], "--graphics-constants");
        if (constants) {
            const char *expected = getenv("RN_PERF_EXPECT_DEVICE"), *dir = getenv("RN_VK_DIR");
            NSString *path = [@(argv[1]) stringByResolvingSymlinksInPath];
            NSString *vk = [path stringByAppendingPathComponent:@"Contents/Resources/vk"];
            NSString *icd = dir ? [[@(dir) stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] stringByResolvingSymlinksInPath] : nil;
            if (!expected || !dir || ![path hasSuffix:@"/Offscreen/RedNaviMTLDriver.bundle"] ||
                ![[NSBundle bundleWithPath:path].bundleIdentifier isEqualToString:@"org.rednavi.RedNaviMTLPreflight"] ||
                !getenv("RN_AIR_TRANSLATOR_DIR") || ![@(getenv("RN_AIR_TRANSLATOR_DIR")) isEqualToString:vk] ||
                (!strcmp(expected, "SwiftShader") ? ![icd.lastPathComponent isEqualToString:@"libvk_swiftshader.dylib"] :
                 (strcmp(expected, "RX 7600 (RADV NAVI33)") || ![@(dir) isEqualToString:vk]))) {
                fprintf(stderr, "graphics constants require a paired offscreen bundle and explicit SwiftShader or RX 7600 ICD\n");
                return 2;
            }
        }
        const BOOL atlas = argc == 3 && !strcmp(argv[2], "--atlas-updates");
        const BOOL residency = argc == 3 && !strcmp(argv[2], "--residency-submit");
        const BOOL noCopy = argc == 3 && !strcmp(argv[2], "--no-copy-transfers");
        // Keep sample lines intact when stdout and driver traces share a log.
        if (noCopy) setvbuf(stdout, NULL, _IOLBF, 0);
        if (noCopy && !getenv("RN_PERF_EXPECT_DEVICE")) {
            fprintf(stderr, "Set RN_PERF_EXPECT_DEVICE for the no-copy benchmark\n");
            return 2;
        }
        if ((atlas || residency) && !strcmp(argv[1], "system")) {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            printf("system Metal: %s (%s)\n", device.name.UTF8String ?: "none", device ? object_getClassName(device) : "-");
            return atlas ? rn_mtl_atlas_bench(device) : rn_mtl_residency_bench(device);
        }
        const char *sdf = getenv("RN_SIM_SDF_FRAGMENT");
        const BOOL mask = getenv("RN_SIM_MASK_PSO") != NULL, astc = getenv("RN_SIM_ASTC_PIXELS") != NULL || getenv("RN_SIM_SRGB_BLUR") != NULL;
        const BOOL simReplay = mask || astc || sdf;
        if (mask + astc + (sdf != NULL) > 1) {
            fprintf(stderr, "choose one simulator replay mode\n");
            return 2;
        }
        if (simReplay) {
            // The simulator replay runs only on the SwiftShader CPU ICD, never on the RX 7600.
            const char *icd = getenv("RN_VK_DIR");
            NSString *resolved = icd ? [[@(icd) stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] stringByResolvingSymlinksInPath] : nil;
            if (![resolved.lastPathComponent isEqualToString:@"libvk_swiftshader.dylib"]) {
                fprintf(stderr, "Simulator replay requires the SwiftShader CPU ICD\n");
                return 2;
            }
            if (!getenv("RN_AIR_TEST") || !*getenv("RN_AIR_TEST") || !getenv("RN_AIR_FUNC") || !*getenv("RN_AIR_FUNC")) {
                fprintf(stderr, "Simulator replay needs RN_AIR_TEST and RN_AIR_FUNC\n");
                return 2;
            }
        }
        struct sigaction sa = {0};
        sa.sa_sigaction = handler; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        static char altstack[65536]; stack_t ss = { altstack, sizeof(altstack), 0 }; sigaltstack(&ss, NULL);
        sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
        NSString *path = argc > 1 ? @(argv[1]) : @"/Library/GPUBundles/RedNaviMTLDriver.bundle";
        if ((getenv("RN_GPU_RENDER_WAIT_TEST") || getenv("RN_GPU_MIXED_WAIT_TEST") ||
             getenv("RN_GPU_TEXTURE_WAIT_TEST") || getenv("RN_GPU_BUFFER_TEXTURE_WAIT_TEST") ||
             getenv("RN_GPU_MIP_WAIT_TEST")) &&
            getenv("RN_GPU_RENDER_WAIT_STAGED_TEST"))
            setenv("RN_VK_EAGER_TEXTURE_READBACK", "1", 1);
        NSBundle *b = [NSBundle bundleWithPath:path];
        NSError *e = nil;
        const BOOL loaded = [b loadAndReturnError:&e];
        printf("bundle load: %d\n", loaded);
        if ((atlas || residency || getenv("RN_PERF_EXPECT_DEVICE")) && !loaded) return 1;
        if (getenv("RN_VK_SELFTEST")) {
            // RADV inside this process, with Metal loaded: the bundle's rn_vk_selftest (RedNaviMTL/rn_vk.c)
            NSString *exe = [b executablePath];
            void *h = dlopen(exe.UTF8String, RTLD_NOLOAD | RTLD_NOW);
            int (*st)(const char *) = h ? dlsym(h, "rn_vk_selftest") : NULL;
            printf("rn_vk_selftest %s\n", st ? "found" : "missing");
            if (st) { int rc = st(getenv("RN_VK_DIR")); printf("rn_vk_selftest -> %d\n", rc); }
            return 0;
        }
        Class k = objc_getClass("RedNaviMTLDevice");
        printf("class: %s\n", k ? class_getName(k) : "nil");
        if (!k) return 1;
        io_service_t s = 0; io_iterator_t it;
        if (IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane, kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
            io_object_t o;
            while (!s && (o = IOIteratorNext(it))) { if (IOObjectConformsTo(o, "IOAccelerator")) s = o; else IOObjectRelease(o); }
        }
        io_name_t cls = "?"; IOObjectGetClass(s, cls);
        printf("accelerator port %u class %s\n", s, cls);
        fflush(stdout);
        id dev = ((id (*)(id, SEL))objc_msgSend)((id)k, sel_registerName("alloc"));
        id r = ((id (*)(id, SEL, unsigned))objc_msgSend)(dev, sel_registerName("initWithAcceleratorPort:"), s);
        printf("initWithAcceleratorPort: -> %p\n", (__bridge void *)r);
        if (s) IOObjectRelease(s);
        if (!r) return 1;
        if (r) {
            printf("class %s, conforms to MTLDevice: %d\n", class_getName(object_getClass(r)), [r conformsToProtocol:@protocol(MTLDevice)]);
            printf("name: %s\n", [[r name] UTF8String]);
            if (constants) return graphicsConstants(r);
            if (atlas) return rn_mtl_atlas_bench(r);
            if (noCopy) return rn_mtl_nocopy_bench(r);
            if (residency) return rn_mtl_residency_bench(r);
            if (getenv("RN_METAL4_TRANSFER_TEST") || getenv("RN_METAL4_COMPUTE_TEST") ||
                getenv("RN_METAL4_RENDER_TEST") || getenv("RN_METAL4_DEPTH_STENCIL_TEST") ||
                getenv("RN_METAL4_TEXTURE_BLIT_TEST") || getenv("RN_METAL4_INDIRECT_DRAW_TEST")) {
#if __has_include(<Metal/MTL4CommandQueue.h>)
                if (@available(macOS 26.0, *)) {
                    if (getenv("RN_METAL4_DEPTH_STENCIL_TEST")) return metal4RenderTest(r, YES, NO);
                    if (getenv("RN_METAL4_RENDER_TEST")) return metal4RenderTest(r, NO, NO);
                    if (getenv("RN_METAL4_INDIRECT_DRAW_TEST")) return metal4RenderTest(r, NO, YES);
                    if (getenv("RN_METAL4_TEXTURE_BLIT_TEST")) return metal4TextureBlitTest(r);
                    return getenv("RN_METAL4_COMPUTE_TEST") ? metal4ComputeTest(r) : metal4TransferTest(r);
                }
#endif
                fprintf(stderr, "Metal 4 tests require the macOS 26 SDK and runtime\n");
                return 1;
            }
            if (getenv("RN_MTL_COLOR_PLANES")) return rn_mtl_color_planes(r, getenv("RN_COLOR_VIDEO"));
            if (getenv("RN_CAPTURE_PRESSURE_TEST")) return capturePressure(r, nil);
            if (getenv("RN_ATTACHMENTS_TEST")) return attachmentTest(r);
            if (getenv("RN_FENCE_TEST")) return fenceTest(r);
            if (getenv("RN_GPU_SYNC_TEST")) return gpuSyncTest(r);
            if (getenv("RN_TEXTURE_DEPENDENCY_TEST")) {
                id<MTLDevice> device = r;
                return rn_test_texture_dependency([device newCommandQueue], [device newCommandQueue], [device newEvent],
                    [device newTextureWithDescriptor:rn_test_texture_array_descriptor()],
                    [device newBufferWithLength:RNTestTextureUploadBytes options:MTLResourceStorageModeShared],
                    [device newBufferWithLength:RNTestTextureDownloadBytes options:MTLResourceStorageModeShared], YES, nil);
            }
            if (argc == 4 && !strcmp(argv[2], "--shared-buffer-peer")) return sharedBufferHandoff(r, nil, path, @(argv[3]));
            if (getenv("RN_SHARED_BUFFER_HANDOFF_TEST")) return sharedBufferHandoff(r, @(argv[0]), path, nil);
            if (getenv("RN_HAZARD_GRAPH_TEST")) {
                id<MTLDevice> device = r;
                return rn_test_hazard_graph(^id<MTLCommandQueue> { return [device newCommandQueue]; },
                    ^id<MTLEvent> { return [device newEvent]; },
                    ^id<MTLBuffer>(NSUInteger length, MTLResourceOptions options) {
                        return [device newBufferWithLength:length options:options];
                    });
            }
            if (getenv("RN_GPU_COMPUTE_WAIT_TEST")) return gpuSubmitWaitTest(r, RNSubmitWaitCompute);
            if (getenv("RN_GPU_MIP_WAIT_TEST")) return gpuSubmitWaitTest(r, RNSubmitWaitMipmaps);
            if (getenv("RN_GPU_BUFFER_TEXTURE_WAIT_TEST")) return gpuSubmitWaitTest(r, RNSubmitWaitBufferTexture);
            if (getenv("RN_GPU_TEXTURE_WAIT_TEST")) return gpuSubmitWaitTest(r, RNSubmitWaitTextureCopy);
            if (getenv("RN_GPU_MIXED_WAIT_TEST")) return gpuSubmitWaitTest(r, RNSubmitWaitMixed);
            if (getenv("RN_GPU_RENDER_WAIT_TEST")) return gpuSubmitWaitTest(r, RNSubmitWaitRender);
            if (getenv("RN_GPU_SUBMIT_WAIT_TEST")) return gpuSubmitWaitTest(r, RNSubmitWaitBlit);
            if (getenv("RN_SUBRESOURCE_TEST")) return textureSubresourceTest(r);
            if (getenv("RN_CUBE_TEST")) return cubeTextureTest(r);
            if (getenv("RN_HEAP_TEST")) return heapTest(r);
            if (getenv("RN_FRAMES_IN_FLIGHT_TEST")) return framesInFlightTest(r);
            if (getenv("RN_ASSET_REUSE_TEST")) return textureReuseTest(r);
            if (getenv("RN_CLIENT_TEXTURE_TEST")) return clientTextureTest(r);
            if (getenv("RN_TEXTURE_CAPS_TEST")) {
                id<MTLDevice> device = r;
                BOOL valid = [device supportsTextureSampleCount:1] && ![device supportsTextureSampleCount:0] &&
                    ![device supportsTextureSampleCount:3] && ![device supportsTextureSampleCount:128];
                const char *supported[] = {"supportsSharedTextureHandles", "supportsCountingOcclusionQuery"};
                for (unsigned i = 0; i < sizeof(supported) / sizeof(supported[0]); i++) {
                    const SEL selector = sel_registerName(supported[i]);
                    const BOOL ok = [device respondsToSelector:selector] && ((BOOL (*)(id, SEL))objc_msgSend)(device, selector);
                    printf("%s reports available: %s\n", supported[i], ok ? "PASS" : "FAIL");
                    valid = valid && ok;
                }
                printf("texture capability checks: %s\n", valid ? "PASS" : "FAIL");
                return !valid;
            }
            if (getenv("RN_METAL3_HW_TEST")) {
                id<MTLDevice> device = r;
                int fail = 0;
                #define M3CHK(label, cond) do { \
                    BOOL _ok = !!(cond); \
                    printf("  [%s] %s\n", _ok ? "PASS" : "FAIL", label); \
                    if (!_ok) fail++; \
                } while (0)
                printf("Metal 3 hardware verification on %s\n", device.name.UTF8String);
                printf("  VRAM recommendedMaxWorkingSetSize = %.2f GiB, maxBufferLength = %.2f MiB\n",
                       (double)device.recommendedMaxWorkingSetSize / (1024.0 * 1024.0 * 1024.0),
                       (double)device.maxBufferLength / (1024.0 * 1024.0));
                M3CHK("MTLGPUFamilyMetal3", [device supportsFamily:MTLGPUFamilyMetal3]);
                M3CHK("MTLGPUFamilyMac2", [device supportsFamily:MTLGPUFamilyMac2]);
                M3CHK("argumentBuffersSupport == Tier2", device.argumentBuffersSupport == MTLArgumentBuffersTier2);
                M3CHK("readWriteTextureSupport == Tier2", device.readWriteTextureSupport == MTLReadWriteTextureTier2);
                M3CHK("supportsRaytracing", device.supportsRaytracing);
                M3CHK("supportsRaytracingFromRender", device.supportsRaytracingFromRender);
                M3CHK("supportsFunctionPointers", device.supportsFunctionPointers);
                M3CHK("supportsFunctionPointersFromRender", device.supportsFunctionPointersFromRender);
                M3CHK("supportsDynamicLibraries", device.supportsDynamicLibraries);
                M3CHK("supportsRenderDynamicLibraries", device.supportsRenderDynamicLibraries);
                M3CHK("supportsPrimitiveMotionBlur == NO (no VK_NV_ray_tracing_motion_blur on RADV)", !device.supportsPrimitiveMotionBlur);
                M3CHK("supportsShaderBarycentricCoordinates", device.supportsShaderBarycentricCoordinates);
                M3CHK("supports32BitMSAA", device.supports32BitMSAA);
                M3CHK("supportsPullModelInterpolation", device.supportsPullModelInterpolation);
                M3CHK("supportsBCTextureCompression", device.supportsBCTextureCompression);
                M3CHK("supportsQueryTextureLOD", device.supportsQueryTextureLOD);
                M3CHK("discrete GPU flags (!unified, !lowPower, !removable)", !device.hasUnifiedMemory && !device.isLowPower && !device.isRemovable);
                M3CHK("recommendedMaxWorkingSetSize >= 4 GiB", device.recommendedMaxWorkingSetSize >= (4ull << 30));
                M3CHK("supportsVertexAmplificationCount:2", [device supportsVertexAmplificationCount:2]);
                MTLSize stSz = [device sparseTileSizeWithTextureType:MTLTextureType2D pixelFormat:MTLPixelFormatBGRA8Unorm sampleCount:1];
                printf("  sparseTileSize(2D, BGRA8) = %lux%lux%lu\n", (unsigned long)stSz.width, (unsigned long)stSz.height, (unsigned long)stSz.depth);
                M3CHK("sparseTileSize non-zero", stSz.width > 0 && stSz.height > 0 && stSz.depth == 1);
                BOOL vrsCap = [device supportsRasterizationRateMapWithLayerCount:1];
                BOOL spCap = [device areProgrammableSamplePositionsSupported];
                BOOL rogCap = [device areRasterOrderGroupsSupported];
                BOOL tileCap = [device respondsToSelector:sel_registerName("supportsTileShaders")] &&
                               ((BOOL (*)(id, SEL))objc_msgSend)(device, sel_registerName("supportsTileShaders"));
                printf("  RX 7600 optional HW caps: VRS=%d, programmableSamplePositions=%d, ROG=%d, tileShaders=%d\n",
                       vrsCap, spCap, rogCap, tileCap);
                M3CHK("areRasterOrderGroupsSupported", rogCap);

                id<MTLCommandQueue> q = [device newCommandQueue];
                M3CHK("newCommandQueue", q != nil);

                // 1. Live RX 7600 Ray Tracing BLAS + TLAS build + compacted size query
                float verts[9] = {0.f, 0.f, 0.f,  1.f, 0.f, 0.f,  0.f, 1.f, 0.f};
                id<MTLBuffer> vbuf = [device newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
                MTLAccelerationStructureTriangleGeometryDescriptor *tri = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
                tri.vertexBuffer = vbuf;
                tri.vertexStride = 12;
                tri.triangleCount = 1;
                tri.opaque = YES;
                MTLPrimitiveAccelerationStructureDescriptor *primDesc = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
                primDesc.geometryDescriptors = @[tri];
                MTLAccelerationStructureSizes blasSz = [device accelerationStructureSizesWithDescriptor:primDesc];
                printf("  RX 7600 BLAS sizes: accel=%lu, buildScratch=%lu, refitScratch=%lu\n",
                       (unsigned long)blasSz.accelerationStructureSize,
                       (unsigned long)blasSz.buildScratchBufferSize,
                       (unsigned long)blasSz.refitScratchBufferSize);
                M3CHK("BLAS sizes > 0", blasSz.accelerationStructureSize > 0 && blasSz.buildScratchBufferSize > 0);
                id<MTLAccelerationStructure> blas = [device newAccelerationStructureWithSize:blasSz.accelerationStructureSize];
                id<MTLBuffer> blasScratch = [device newBufferWithLength:blasSz.buildScratchBufferSize options:MTLResourceStorageModePrivate];
                id<MTLBuffer> compactSizeBuf = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
                memset(compactSizeBuf.contents, 0, 16);
                M3CHK("allocate BLAS + scratch", blas != nil && blasScratch != nil && blas.gpuResourceID._impl != 0);

                MTLAccelerationStructureInstanceDescriptor inst = {0};
                inst.transformationMatrix.columns[0] = (MTLPackedFloat3){1.f, 0.f, 0.f};
                inst.transformationMatrix.columns[1] = (MTLPackedFloat3){0.f, 1.f, 0.f};
                inst.transformationMatrix.columns[2] = (MTLPackedFloat3){0.f, 0.f, 1.f};
                inst.transformationMatrix.columns[3] = (MTLPackedFloat3){0.f, 0.f, 0.f};
                inst.mask = 0xff;
                inst.accelerationStructureIndex = 0;
                id<MTLBuffer> instBuf = [device newBufferWithBytes:&inst length:sizeof(inst) options:MTLResourceStorageModeShared];
                MTLInstanceAccelerationStructureDescriptor *instDesc = [MTLInstanceAccelerationStructureDescriptor descriptor];
                instDesc.instanceDescriptorBuffer = instBuf;
                instDesc.instanceCount = 1;
                instDesc.instancedAccelerationStructures = @[blas];
                MTLAccelerationStructureSizes tlasSz = [device accelerationStructureSizesWithDescriptor:instDesc];
                printf("  RX 7600 TLAS sizes: accel=%lu, buildScratch=%lu\n",
                       (unsigned long)tlasSz.accelerationStructureSize, (unsigned long)tlasSz.buildScratchBufferSize);
                id<MTLAccelerationStructure> tlas = [device newAccelerationStructureWithSize:tlasSz.accelerationStructureSize];
                id<MTLBuffer> tlasScratch = [device newBufferWithLength:tlasSz.buildScratchBufferSize options:MTLResourceStorageModePrivate];
                M3CHK("allocate TLAS + scratch", tlas != nil && tlasScratch != nil && tlas.gpuResourceID._impl != 0);

                id<MTLCommandBuffer> rtCb = [q commandBuffer];
                id<MTLAccelerationStructureCommandEncoder> asEnc = [rtCb accelerationStructureCommandEncoder];
                M3CHK("accelerationStructureCommandEncoder", asEnc != nil);
                [asEnc buildAccelerationStructure:blas descriptor:primDesc scratchBuffer:blasScratch scratchBufferOffset:0];
                [asEnc writeCompactedAccelerationStructureSize:blas toBuffer:compactSizeBuf offset:0 sizeDataType:MTLDataTypeUInt];
                [asEnc buildAccelerationStructure:tlas descriptor:instDesc scratchBuffer:tlasScratch scratchBufferOffset:0];
                [asEnc endEncoding];
                [rtCb commit];
                [rtCb waitUntilCompleted];
                uint32_t compactedBytes = *(const uint32_t *)compactSizeBuf.contents;
                printf("  RX 7600 RT build status=%ld, compactedBytes=%u\n", (long)rtCb.status, compactedBytes);
                M3CHK("RX 7600 BLAS+TLAS build completed", rtCb.status == MTLCommandBufferStatusCompleted);
                M3CHK("RX 7600 writeCompactedSize > 0", compactedBytes > 0);

                // 2. Live RX 7600 Sparse Texture Heap + vkQueueBindSparse Map/Unmap
                MTLHeapDescriptor *shd = [MTLHeapDescriptor new];
                shd.type = MTLHeapTypeSparse;
                shd.storageMode = MTLStorageModePrivate;
                shd.size = 2 * 1024 * 1024;
                id<MTLHeap> sparseHeap = [device newHeapWithDescriptor:shd];
                M3CHK("newHeapWithDescriptor(Sparse)", sparseHeap != nil && sparseHeap.type == MTLHeapTypeSparse);
                MTLTextureDescriptor *std = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:512 height:512 mipmapped:YES];
                std.storageMode = MTLStorageModePrivate;
                std.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
                id<MTLTexture> sparseTex = [sparseHeap newTextureWithDescriptor:std];
                M3CHK("sparseHeap newTextureWithDescriptor", sparseTex != nil && sparseTex.isSparse);
                id<MTLCommandBuffer> spCb = [q commandBuffer];
                id<MTLResourceStateCommandEncoder> rsEnc = [spCb resourceStateCommandEncoder];
                M3CHK("resourceStateCommandEncoder", rsEnc != nil);
                [rsEnc updateTextureMapping:sparseTex mode:MTLSparseTextureMappingModeMap region:MTLRegionMake2D(0, 0, 2, 2) mipLevel:0 slice:0];
                [rsEnc updateTextureMapping:sparseTex mode:MTLSparseTextureMappingModeUnmap region:MTLRegionMake2D(0, 0, 2, 2) mipLevel:0 slice:0];
                [rsEnc endEncoding];
                [spCb commit];
                [spCb waitUntilCompleted];
                printf("  RX 7600 sparse bind status=%ld\n", (long)spCb.status);
                M3CHK("RX 7600 vkQueueBindSparse completed", spCb.status == MTLCommandBufferStatusCompleted);

                // 3. Live RX 7600 Argument Buffer Tier 2 Encoding (Buffer + Texture + Sampler + AS)
                MTLArgumentDescriptor *ad0 = [MTLArgumentDescriptor argumentDescriptor];
                ad0.dataType = MTLDataTypePointer; ad0.index = 0; ad0.access = MTLBindingAccessReadOnly;
                MTLArgumentDescriptor *ad1 = [MTLArgumentDescriptor argumentDescriptor];
                ad1.dataType = MTLDataTypeTexture; ad1.index = 1; ad1.textureType = MTLTextureType2D; ad1.access = MTLBindingAccessReadOnly;
                MTLArgumentDescriptor *ad2 = [MTLArgumentDescriptor argumentDescriptor];
                ad2.dataType = MTLDataTypeSampler; ad2.index = 2;
                MTLArgumentDescriptor *ad3 = [MTLArgumentDescriptor argumentDescriptor];
                ad3.dataType = MTLDataTypeInstanceAccelerationStructure; ad3.index = 3;
                id<MTLArgumentEncoder> argEnc = [device newArgumentEncoderWithArguments:@[ad0, ad1, ad2, ad3]];
                M3CHK("newArgumentEncoderWithArguments (Tier 2)", argEnc != nil && argEnc.encodedLength >= 32);
                id<MTLBuffer> argBuf = [device newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
                MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
                id<MTLTexture> tex2 = [device newTextureWithDescriptor:td2];
                MTLSamplerDescriptor *sd2 = [MTLSamplerDescriptor new];
                sd2.supportArgumentBuffers = YES;
                id<MTLSamplerState> samp2 = [device newSamplerStateWithDescriptor:sd2];
                [argEnc setArgumentBuffer:argBuf offset:0];
                [argEnc setBuffer:vbuf offset:0 atIndex:0];
                [argEnc setTexture:tex2 atIndex:1];
                [argEnc setSamplerState:samp2 atIndex:2];
                [argEnc setAccelerationStructure:tlas atIndex:3];
                const uint64_t *argWords = (const uint64_t *)argBuf.contents;
                printf("  RX 7600 Tier2 ArgBuf encodedLength=%lu, words=[0x%llx, 0x%llx, 0x%llx, 0x%llx]\n",
                       (unsigned long)argEnc.encodedLength,
                       (unsigned long long)argWords[0], (unsigned long long)argWords[1],
                       (unsigned long long)argWords[2], (unsigned long long)argWords[3]);
                M3CHK("Tier2 ArgBuf non-zero handles (BDA+tex+samp+AS)", argWords[0] != 0 && argWords[1] != 0 && argWords[3] != 0);

                // 4. Live RX 7600 VRS RasterizationRateMap (when supported by hardware)
                if (vrsCap) {
                    float hr[2] = {0.5f, 0.5f}, vr[2] = {0.5f, 0.5f};
                    MTLRasterizationRateLayerDescriptor *layer = [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:MTLSizeMake(2, 2, 0) horizontal:hr vertical:vr];
                    MTLRasterizationRateMapDescriptor *vdesc = [MTLRasterizationRateMapDescriptor rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(1920, 1080, 0) layer:layer];
                    id<MTLRasterizationRateMap> vrm = [device newRasterizationRateMapWithDescriptor:vdesc];
                    M3CHK("newRasterizationRateMapWithDescriptor", vrm != nil && vrm.layerCount == 1);
                }

                #undef M3CHK
                printf("Metal 3 RX 7600 hardware verification: %s (%d failures)\n", fail == 0 ? "PASS" : "FAIL", fail);
                return fail ? 1 : 0;
            }
            if (getenv("RN_BINDING_RESET_TEST")) {
                void *h = dlopen(b.executablePath.UTF8String, RTLD_NOLOAD | RTLD_NOW);
                int (*test)(id<MTLDevice>) = h ? dlsym(h, "rn_test_binding_reset") : NULL;
                if (!test) { printf("binding reset test entry missing\n"); return 1; }
                return test(r);
            }
            if (getenv("RN_STITCH_TEST")) {
                // CoreImage builds stitched libraries (iconservicesagent crashed in the base class's newLibraryWithStitchedDescriptor:error: on this device). The plug-in cannot stitch yet:
                // the call must return nil and a filled NSError, for the synchronous and the asynchronous form, with and without functions in the descriptor, and not crash.
                id<MTLDevice> d = (id<MTLDevice>)r;
                MTLFunctionStitchingFunctionNode *fn = [[MTLFunctionStitchingFunctionNode alloc] initWithName:@"f" arguments:@[] controlDependencies:@[]];
                MTLFunctionStitchingGraph *g = [[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"stitched" nodes:@[] outputNode:fn attributes:@[]];
                MTLStitchedLibraryDescriptor *sd = [MTLStitchedLibraryDescriptor new];
                sd.functionGraphs = @[g];
                int bad = 0;
                for (int pass = 0; pass < 2; pass++) {
                    if (pass == 1 && getenv("RN_STITCH_TEST") && strlen(getenv("RN_STITCH_TEST")) > 1) {       // a path: functions from that library go into the descriptor
                        NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_STITCH_TEST"))];
                        dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                        id<MTLLibrary> lib = [d newLibraryWithData:dd error:nil];
                        NSMutableArray *fs = [NSMutableArray new];
                        for (NSString *n in lib.functionNames) { id<MTLFunction> f = [lib newFunctionWithName:n]; if (f) [fs addObject:f]; }
                        sd.functions = fs;
                        if (fs.count) {                              // a graph made of a function that exists, as CoreImage's are
                            NSString *fname = lib.functionNames.firstObject;
                            MTLFunctionStitchingFunctionNode *rn = [[MTLFunctionStitchingFunctionNode alloc] initWithName:fname arguments:@[] controlDependencies:@[]];
                            sd.functionGraphs = @[[[MTLFunctionStitchingGraph alloc] initWithFunctionName:@"stitched" nodes:@[] outputNode:rn attributes:@[]]];
                        }
                    }
                    NSError *e = nil;
                    id<MTLLibrary> l = [d newLibraryWithStitchedDescriptor:sd error:&e];
                    printf("stitched library (%s): %s, error %s\n", pass ? "with functions" : "no functions", l ? "a library" : "nil", e ? e.localizedDescription.UTF8String : "none");
                    if (!l && !e) bad++;
                    __block BOOL called = NO; __block BOOL gotErr = NO;
                    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                    [d newLibraryWithStitchedDescriptor:sd completionHandler:^(id<MTLLibrary> lib2, NSError *err2) { called = YES; gotErr = lib2 == nil && err2 != nil; dispatch_semaphore_signal(sem); }];
                    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
                    printf("  asynchronous: handler called %d, nil with an error %d\n", called, gotErr);
                    if (!called || !gotErr) bad++;
                }
                printf("stitched libraries through Metal on RADV: %s\n", bad ? "FAILED" : "all checks passed");
                return bad;
            }
            if (getenv("RN_DEPTH_TEST")) {
                // Depth test through the official API, on vk_tri.metallib: a 40 x 24 RGBA8 target and a Depth32Float_Stencil8 texture. Triangle A (z 0.3, vertex colours) is drawn first, then triangle B
                // (same corners, z 0.7, farther, tint black). With a Less depth state B must be rejected, the corners of A stay red, green and blue. With Always B overwrites A and the pixel is black.
                // A third pass draws B nearer (z 0.1) after A with Less: B wins. A stencil pass: Equal 1 with a cleared stencil of 0 rejects everything.
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_DEPTH_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 50; }
                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.vertexFunction = [lib newFunctionWithName:@"tri_vertex"];
                pd.fragmentFunction = [lib newFunctionWithName:@"tri_fragment"];
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                id<MTLRenderPipelineState> rps = [d newRenderPipelineStateWithDescriptor:pd error:&e];
                printf("render pipeline %p with depth, error: %s\n", (__bridge void *)rps, e ? e.localizedDescription.UTF8String : "none");
                if (!rps) return 51;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:40 height:24 mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> target = [d newTextureWithDescriptor:td];
                MTLTextureDescriptor *zd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:40 height:24 mipmapped:NO];
                zd.usage = MTLTextureUsageRenderTarget; zd.storageMode = MTLStorageModePrivate;
                id<MTLTexture> ztex = [d newTextureWithDescriptor:zd];
                printf("depth texture %p\n", (__bridge void *)ztex);
                if (!target || !ztex) return 52;
                id<MTLCommandQueue> q = [d newCommandQueue];
                int fails = 0;
                // case: A's z, B's z, B's compare function, stencil compare (Always: none), expected the pixel near the red corner is red (YES) or black (NO) or grey (stencil reject)
                struct { float za, zb; MTLCompareFunction cmp; MTLCompareFunction scmp; int expect; const char *name; } cases[] = {
                    {0.3f, 0.7f, MTLCompareFunctionLess, MTLCompareFunctionAlways, 1, "farther triangle rejected (Less)"},
                    {0.3f, 0.7f, MTLCompareFunctionAlways, MTLCompareFunctionAlways, 2, "Always: the later triangle overwrites"},
                    {0.7f, 0.3f, MTLCompareFunctionLess, MTLCompareFunctionAlways, 2, "nearer triangle drawn later wins (Less)"},
                    {0.3f, 0.7f, MTLCompareFunctionLess, MTLCompareFunctionEqual, 3, "stencil Equal 1 against a cleared 0 rejects everything"},
                };
                for (unsigned t = 0; t < sizeof(cases) / sizeof(cases[0]); t++) {
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = target; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.2, 0.2, 1.0);
                    rpd.depthAttachment.texture = ztex; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
                    rpd.stencilAttachment.texture = ztex; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
                    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
                    dsd.depthCompareFunction = cases[t].cmp; dsd.depthWriteEnabled = YES;
                    MTLStencilDescriptor *sd = [MTLStencilDescriptor new]; sd.stencilCompareFunction = cases[t].scmp;
                    dsd.frontFaceStencil = sd; dsd.backFaceStencil = sd;
                    id<MTLDepthStencilState> st = [d newDepthStencilStateWithDescriptor:dsd];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    if (!enc) { printf("no render encoder\n"); return 53; }
                    [enc setRenderPipelineState:rps];
                    [enc setDepthStencilState:st];
                    [enc setStencilReferenceValue:1];
                    const float col[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
                    for (int tri = 0; tri < 2; tri++) {
                        const float z = tri ? cases[t].zb : cases[t].za;
                        const float pos[3][4] = {{-1, 1, z, 1}, {0, 1, z, 1}, {-1, 0, z, 1}};
                        const float tint[4] = {tri ? 0.f : 1.f, tri ? 0.f : 1.f, tri ? 0.f : 1.f, 1};
                        [enc setVertexBytes:pos length:sizeof(pos) atIndex:0];
                        [enc setVertexBytes:col length:sizeof(col) atIndex:1];
                        [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    uint8_t px[40 * 24 * 4];
                    [target getBytes:px bytesPerRow:40 * 4 fromRegion:MTLRegionMake2D(0, 0, 40, 24) mipmapLevel:0];
                    const uint8_t *a = px + (1 * 40 + 2) * 4;
                    const int red = a[0] > 180 && a[1] < 70 && a[2] < 70, black = a[0] < 20 && a[1] < 20 && a[2] < 20, grey = a[0] == 51 && a[1] == 51 && a[2] == 51;
                    const int ok = cases[t].expect == 1 ? red : cases[t].expect == 2 ? black : grey;
                    printf("  %s: pixel (2,1) = %u %u %u, status %ld: %s\n", cases[t].name, a[0], a[1], a[2], (long)cb.status, ok ? "ok" : "FAIL");
                    if (!ok) fails++;
                }
                printf("depth and stencil through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails;
            }
            if (getenv("RN_TRI_TEST")) {
                // A render pipeline from a .metallib (mesa-bridge/test/vk_tri.metal) through the official API: a 40 x 24 RGBA8 target cleared to grey, one triangle in the top-left
                // quadrant of Metal's clip space (x from -1 to 0, y from 0 to 1: pixels x < 20, y < 12, a different colour at each corner). The asserts catch a flipped image (the bottom-left
                // must stay grey), varyings that do not meet (the colours) and anything drawn outside the triangle's quadrant.
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_TRI_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 50; }
                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.vertexFunction = [lib newFunctionWithName:@"tri_vertex"];
                pd.fragmentFunction = [lib newFunctionWithName:@"tri_fragment"];
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                id<MTLRenderPipelineState> rps = [d newRenderPipelineStateWithDescriptor:pd error:&e];
                printf("render pipeline %p, error: %s\n", (__bridge void *)rps, e ? e.localizedDescription.UTF8String : "none");
                if (!rps) return 51;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:40 height:24 mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> target = [d newTextureWithDescriptor:td];
                if (!target) { printf("no target texture\n"); return 52; }
                const float pos[3][4] = {{-1, 1, 0, 1}, {0, 1, 0, 1}, {-1, 0, 0, 1}};
                const float col[3][4] = {{1, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};
                const float tint[4] = {1, 1, 1, 1};
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = target;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.2, 0.2, 1.0);
                id<MTLCommandQueue> q = [d newCommandQueue];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                if (!enc) { printf("no render encoder\n"); return 53; }
                [enc setRenderPipelineState:rps];
                if (getenv("RN_SKIPPED_BINDING_TEST")) {
                    // A skipped draw fills the vertex descriptor arguments with
                    // nonzero offsets before its missing fragment buffer is found.
                    // The following setBytes draw must start with fresh arguments.
                    id<MTLBuffer> arena = [d newBufferWithLength:16384 options:MTLResourceStorageModeShared];
                    if (!arena) return 54;
                    memcpy((uint8_t *)arena.contents + 4096, pos, sizeof(pos));
                    memcpy((uint8_t *)arena.contents + 8192, col, sizeof(col));
                    [enc setVertexBuffer:arena offset:4096 atIndex:0];
                    [enc setVertexBuffer:arena offset:8192 atIndex:1];
                    [enc setFragmentBuffer:nil offset:0 atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
                [enc setVertexBytes:pos length:sizeof(pos) atIndex:0];
                [enc setVertexBytes:col length:sizeof(col) atIndex:1];
                [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                uint8_t px[40 * 24 * 4];
                [target getBytes:px bytesPerRow:40 * 4 fromRegion:MTLRegionMake2D(0, 0, 40, 24) mipmapLevel:0];
                #define PX(x, y) (px + ((y) * 40 + (x)) * 4)
                int bad = 0, inTri = 0;
                for (int y = 0; y < 24; y++) for (int x = 0; x < 40; x++) {
                    const uint8_t *p = PX(x, y);
                    const int grey = p[0] == 51 && p[1] == 51 && p[2] == 51 && p[3] == 255;
                    if (!grey) inTri++;
                    if (!grey && (x >= 20 || y >= 12)) { if (bad < 5) printf("  drawn outside the quadrant: (%d,%d) = %u %u %u %u\n", x, y, p[0], p[1], p[2], p[3]); bad++; }
                }
                const uint8_t *a = PX(2, 1), *b = PX(14, 1), *c = PX(2, 9), *far = PX(39, 23), *bl = PX(2, 22);
                printf("status %ld, error %s; %d pixels differ from the clear colour (a half of the 20 x 12 quadrant is about 120)\n", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none", inTri);
                printf("near the red corner (2,1): %u %u %u; near green (14,1): %u %u %u; near blue (2,9): %u %u %u; bottom-right: %u %u %u; bottom-left: %u %u %u\n",
                       a[0], a[1], a[2], b[0], b[1], b[2], c[0], c[1], c[2], far[0], far[1], far[2], bl[0], bl[1], bl[2]);
                int fails = bad;
                if (!(a[0] > 180 && a[1] < 70 && a[2] < 70)) { printf("  FAIL: the red corner is not red\n"); fails++; }
                if (!(b[1] > 140 && b[0] < 110 && b[2] < 110)) { printf("  FAIL: the green corner is not green\n"); fails++; }
                if (!(c[2] > 140 && c[0] < 110 && c[1] < 110)) { printf("  FAIL: the blue corner is not blue\n"); fails++; }
                if (!(far[0] == 51 && far[1] == 51 && far[2] == 51)) { printf("  FAIL: the bottom-right is not the clear colour\n"); fails++; }
                if (!(bl[0] == 51 && bl[1] == 51 && bl[2] == 51)) { printf("  FAIL: the bottom-left is not the clear colour (image flipped?)\n"); fails++; }
                if (inTri < 100 || inTri > 140) { printf("  FAIL: the triangle covers %d pixels, not about 120\n", inTri); fails++; }
                printf("render encoder through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                if (!fails && getenv("RN_PRESENT_SECONDS")) {
                    // To the screen: the same triangle, at the display's size, in a Metal texture; the pixels go to display surface 1 (rn_bridge_scanout, XRGB8888 = B G R X
                    // in memory) and rn_bridge_present flips to it. Surface 0 stays the desktop's and comes back at the end.
                    const char *dir = getenv("RN_VK_DIR");
                    char lp[1024]; snprintf(lp, sizeof(lp), "%s/libvulkan_radeon.dylib", dir ? dir : ".");
                    void *lib2 = dlopen(lp, RTLD_LAZY);
                    int (*scanout)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *) = lib2 ? dlsym(lib2, "rn_bridge_scanout") : NULL;
                    int (*present)(uint32_t, int) = lib2 ? dlsym(lib2, "rn_bridge_present") : NULL;
                    uint32_t W = 0, H = 0, pitch = 0; void *scan = NULL; size_t slen = 0;
                    if (!scanout || !present || scanout(1, &W, &H, &pitch, &scan, &slen)) { printf("no display surface (needs rednavi_fb=1 and the bridge)\n"); return 60; }
                    printf("display surface 1: %ux%u, pitch %u\n", W, H, pitch);
                    MTLTextureDescriptor *bt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
                    bt.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                    id<MTLTexture> big = [d newTextureWithDescriptor:bt];
                    if (!big) { printf("no display-size texture\n"); return 61; }
                    // a full-screen triangle (x from -1 to 1, y from -1 to 1 on the lower-left half), a dark blue background
                    const float bpos[3][4] = {{-0.8f, -0.8f, 0, 1}, {0.8f, -0.8f, 0, 1}, {0, 0.8f, 0, 1}};
                    rpd.colorAttachments[0].texture = big;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.05, 0.2, 1.0);
                    cb = [q commandBuffer];
                    enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setRenderPipelineState:rps];
                    [enc setVertexBytes:bpos length:sizeof(bpos) atIndex:0];
                    [enc setVertexBytes:col length:sizeof(col) atIndex:1];
                    [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    uint8_t *row = malloc((size_t)W * 4);
                    for (uint32_t y = 0; y < H; y++) {
                        [big getBytes:row bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, y, W, 1) mipmapLevel:0];
                        uint8_t *dst = (uint8_t *)scan + (size_t)y * pitch;
                        for (uint32_t x = 0; x < W; x++) { dst[x*4] = row[x*4+2]; dst[x*4+1] = row[x*4+1]; dst[x*4+2] = row[x*4]; dst[x*4+3] = 255; }
                    }
                    free(row);
                    int pr = present(1, 1);
                    printf("rn_bridge_present(1) -> %d; triangle on the screen for %s s\n", pr, getenv("RN_PRESENT_SECONDS"));
                    fflush(stdout);
                    sleep((unsigned)atoi(getenv("RN_PRESENT_SECONDS")));
                    pr = present(0, 1);
                    printf("rn_bridge_present(0) -> %d (desktop back)\n", pr);
                }
                return fails ? 1 : 0;
            }
            if (getenv("RN_QUAD_TEST") || getenv("RN_IOSURFACE_TEST")) {
                // [[stage_in]] with a vertex descriptor, a texture sampled in the fragment function with a runtime sampler state, and alpha blending (mesa-bridge/test/vk_quad.metal).
                // Pass 1 on a 32 x 32 target: a quad over the whole target with a 2 x 2 texture (top-left red, top-right green, bottom-left blue, bottom-right white), blending off;
                // then a small square inside the bottom-right quadrant with its colour (0.5, 0, 0, 0.5) and the blend state One / OneMinusSourceAlpha (premultiplied): over white it
                // gives (1, 0.5, 0.5, 1). The vertices of the quad come from an MTLBuffer, those of the square from setVertexBytes.
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_QUAD_TEST") ? getenv("RN_QUAD_TEST") : getenv("RN_IOSURFACE_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 70; }
                MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
                vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
                vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
                vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
                vd.layouts[0].stride = 32;
                id<MTLRenderPipelineState> rps[2];
                for (int blend = 0; blend < 2; blend++) {
                    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                    pd.vertexFunction = [lib newFunctionWithName:@"quad_vertex"];
                    pd.fragmentFunction = [lib newFunctionWithName:@"quad_fragment"];
                    pd.vertexDescriptor = vd;
                    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                    if (blend) {
                        pd.colorAttachments[0].blendingEnabled = YES;
                        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
                        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                    }
                    e = nil;
                    rps[blend] = [d newRenderPipelineStateWithDescriptor:pd error:&e];
                    printf("pipeline (blending %s): %p, error: %s\n", blend ? "on" : "off", (__bridge void *)rps[blend], e ? e.localizedDescription.UTF8String : "none");
                    if (!rps[blend]) return 71;
                }
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead;
                // RN_IOSURFACE_TEST: the sampled 2 x 2 texture and the 32 x 32 target are both IOSurfaces (pitch padded to 256 bytes), the texels are written into the first one through its
                // base address and the result is read from the second one's base address, with no getBytes: the copies at the command buffer's borders are what is under test.
                const int io = getenv("RN_IOSURFACE_TEST") != NULL;
                IOSurfaceRef surfTex = NULL, surfTarget = NULL;
                const uint8_t texels[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
                id<MTLTexture> tex = nil;
                if (io) {
                    surfTex = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @2, (id)kIOSurfaceHeight: @2, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @('RGBA')});
                    surfTarget = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @('RGBA')});
                    if (!surfTex || !surfTarget) { printf("IOSurfaceCreate failed\n"); return 73; }
                    printf("IOSurfaces: pitch %zu and %zu\n", IOSurfaceGetBytesPerRow(surfTex), IOSurfaceGetBytesPerRow(surfTarget));
                    IOSurfaceLock(surfTex, 0, NULL);
                    for (int y = 0; y < 2; y++) memcpy((uint8_t *)IOSurfaceGetBaseAddress(surfTex) + y * IOSurfaceGetBytesPerRow(surfTex), texels[y * 2], 8);
                    IOSurfaceUnlock(surfTex, 0, NULL);
                    IOSurfaceLock(surfTarget, 0, NULL);
                    memset(IOSurfaceGetBaseAddress(surfTarget), 0x7f, IOSurfaceGetAllocSize(surfTarget));      // so a missing write-back shows
                    IOSurfaceUnlock(surfTarget, 0, NULL);
                    tex = [d newTextureWithDescriptor:td iosurface:surfTex plane:0];
                } else {
                    tex = [d newTextureWithDescriptor:td];
                    [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
                }
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
                sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
                id<MTLSamplerState> smp = [d newSamplerStateWithDescriptor:sd];
                MTLTextureDescriptor *tt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
                tt.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> target = io ? [d newTextureWithDescriptor:tt iosurface:surfTarget plane:0] : [d newTextureWithDescriptor:tt];
                if (!tex || !smp || !target) { printf("no texture or sampler\n"); return 72; }
                typedef struct { float pos[2], uv[2], color[4]; } V;
                const V quad[6] = {{{-1, 1}, {0, 0}, {1, 1, 1, 1}}, {{-1, -1}, {0, 1}, {1, 1, 1, 1}}, {{1, 1}, {1, 0}, {1, 1, 1, 1}},
                                   {{1, 1}, {1, 0}, {1, 1, 1, 1}}, {{-1, -1}, {0, 1}, {1, 1, 1, 1}}, {{1, -1}, {1, 1}, {1, 1, 1, 1}}};
                const float sc[4] = {0.5f, 0, 0, 0.5f};
                const V sq[6] = {{{0.25f, -0.25f}, {0.9f, 0.9f}, {0.5f, 0, 0, 0.5f}}, {{0.25f, -0.75f}, {0.9f, 0.9f}, {0.5f, 0, 0, 0.5f}}, {{0.75f, -0.25f}, {0.9f, 0.9f}, {0.5f, 0, 0, 0.5f}},
                                 {{0.75f, -0.25f}, {0.9f, 0.9f}, {0.5f, 0, 0, 0.5f}}, {{0.25f, -0.75f}, {0.9f, 0.9f}, {0.5f, 0, 0, 0.5f}}, {{0.75f, -0.75f}, {0.9f, 0.9f}, {0.5f, 0, 0, 0.5f}}};
                (void)sc;
                id<MTLBuffer> vb = [d newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                rpd.colorAttachments[0].texture = target;
                rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
                id<MTLCommandQueue> q = [d newCommandQueue];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setFragmentTexture:tex atIndex:0];
                [enc setFragmentSamplerState:smp atIndex:0];
                [enc setRenderPipelineState:rps[0]];
                [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setRenderPipelineState:rps[1]];
                [enc setVertexBytes:sq length:sizeof(sq) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                uint8_t px[32 * 32 * 4];
                if (io) {
                    IOSurfaceLock(surfTarget, kIOSurfaceLockReadOnly, NULL);
                    for (int y = 0; y < 32; y++) memcpy(px + y * 128, (uint8_t *)IOSurfaceGetBaseAddress(surfTarget) + y * IOSurfaceGetBytesPerRow(surfTarget), 128);
                    IOSurfaceUnlock(surfTarget, kIOSurfaceLockReadOnly, NULL);
                } else [target getBytes:px bytesPerRow:32 * 4 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
                struct { int x, y; int want[4]; const char *what; } probes[] = {
                    {8, 8, {255, 0, 0, 255}, "top-left texel (red)"}, {24, 8, {0, 255, 0, 255}, "top-right texel (green)"}, {8, 24, {0, 0, 255, 255}, "bottom-left texel (blue)"},
                    {30, 30, {255, 255, 255, 255}, "bottom-right texel (white), outside the square"}, {18, 24, {255, 255, 255, 255}, "left of the square"}, {24, 18, {255, 255, 255, 255}, "above the square"},
                    {24, 24, {255, 128, 128, 255}, "inside the square: (0.5,0,0,0.5) blended over white"}};
                int fails = 0;
                for (unsigned i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
                    const uint8_t *p = px + (probes[i].y * 32 + probes[i].x) * 4;
                    int ok = 1;
                    for (int c = 0; c < 4; c++) if (abs((int)p[c] - probes[i].want[c]) > 3) ok = 0;
                    printf("  (%d,%d) %s: %u %u %u %u %s\n", probes[i].x, probes[i].y, probes[i].what, p[0], p[1], p[2], p[3], ok ? "ok" : "FAIL");
                    if (!ok) fails++;
                }
                printf("status %ld, error %s\n", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                if (cb.status != MTLCommandBufferStatusCompleted) fails++;
                printf("stage_in + texture + blending through Metal on RADV%s: %s\n", io ? " (IOSurface texture and target)" : "", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_BLIT_TEST")) {
                // The blit encoder through the official API: buffer to texture (row pitch 80 bytes for a 64-byte row), texture to texture (a sub-rectangle at an offset), texture to
                // buffer (pitch 96, offset 32), fillBuffer, buffer to buffer, and a copy into an IOSurface-backed texture (pitch 256) checked through the surface's base address.
                id<MTLDevice> d = (id<MTLDevice>)r;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:8 mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                id<MTLTexture> A = [d newTextureWithDescriptor:td], B = [d newTextureWithDescriptor:td];
                uint8_t zeros[16 * 8 * 4] = {0};
                [B replaceRegion:MTLRegionMake2D(0, 0, 16, 8) mipmapLevel:0 withBytes:zeros bytesPerRow:64];
                uint8_t srcData[80 * 8], expA[16 * 8 * 4], expB[16 * 8 * 4];
                for (int i = 0; i < 80 * 8; i++) srcData[i] = (uint8_t)(i * 7 + 3);
                for (int y = 0; y < 8; y++) memcpy(expA + y * 64, srcData + y * 80, 64);
                memset(expB, 0, sizeof(expB));
                for (int y = 0; y < 4; y++) memcpy(expB + ((3 + y) * 16 + 5) * 4, expA + ((1 + y) * 16 + 2) * 4, 8 * 4);
                id<MTLBuffer> sb = [d newBufferWithBytes:srcData length:sizeof(srcData) options:MTLResourceStorageModeShared];
                id<MTLBuffer> out = [d newBufferWithLength:96 * 8 + 32 options:MTLResourceStorageModeShared];
                id<MTLBuffer> f1 = [d newBufferWithLength:64 options:MTLResourceStorageModeShared], f2 = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
                memset(out.contents, 0x55, out.length); memset(f1.contents, 0x11, 64); memset(f2.contents, 0x22, 64);
                IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @16, (id)kIOSurfaceHeight: @8, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @('RGBA')});
                IOSurfaceLock(surf, 0, NULL); memset(IOSurfaceGetBaseAddress(surf), 0x7f, IOSurfaceGetAllocSize(surf)); IOSurfaceUnlock(surf, 0, NULL);
                id<MTLTexture> S = surf ? [d newTextureWithDescriptor:td iosurface:surf plane:0] : nil;
                if (!A || !B || !sb || !out || !S) { printf("no resources\n"); return 80; }
                id<MTLCommandQueue> q = [d newCommandQueue];
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                if (!be) { printf("no blit encoder\n"); return 81; }
                [be copyFromBuffer:sb sourceOffset:0 sourceBytesPerRow:80 sourceBytesPerImage:80 * 8 sourceSize:MTLSizeMake(16, 8, 1) toTexture:A destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [be copyFromTexture:A sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2, 1, 0) sourceSize:MTLSizeMake(8, 4, 1) toTexture:B destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(5, 3, 0)];
                [be copyFromTexture:B sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 8, 1) toBuffer:out destinationOffset:32 destinationBytesPerRow:96 destinationBytesPerImage:96 * 8];
                [be fillBuffer:f1 range:NSMakeRange(8, 32) value:0xAB];
                [be copyFromBuffer:f1 sourceOffset:4 toBuffer:f2 destinationOffset:8 size:16];
                [be copyFromTexture:A toTexture:S];
                [be endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                int fails = 0;
                printf("status %ld, error %s\n", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                if (cb.status != MTLCommandBufferStatusCompleted) fails++;
                const uint8_t *o = out.contents;
                int bad = 0;
                for (int i = 0; i < 32; i++) if (o[i] != 0x55) bad++;
                for (int y = 0; y < 8; y++) { for (int x = 0; x < 64; x++) if (o[32 + y * 96 + x] != expB[y * 64 + x]) bad++; for (int x = 64; x < 96; x++) if (o[32 + y * 96 + x] != 0x55) bad++; }
                printf("buffer -> texture -> texture -> buffer: %d bytes wrong\n", bad); fails += bad != 0;
                const uint8_t *g1 = f1.contents, *g2 = f2.contents;
                bad = 0;
                for (int i = 0; i < 64; i++) { if (g1[i] != ((i >= 8 && i < 40) ? 0xAB : 0x11)) bad++; }
                for (int i = 0; i < 64; i++) { uint8_t want = (i >= 8 && i < 24) ? g1[4 + i - 8] : 0x22; if (g2[i] != want) bad++; }
                printf("fillBuffer and buffer -> buffer: %d bytes wrong\n", bad); fails += bad != 0;
                bad = 0;
                IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
                for (int y = 0; y < 8; y++) for (int x = 0; x < 64; x++) if (((uint8_t *)IOSurfaceGetBaseAddress(surf))[y * IOSurfaceGetBytesPerRow(surf) + x] != expA[y * 64 + x]) bad++;
                IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                printf("texture -> IOSurface texture: %d bytes wrong\n", bad); fails += bad != 0;
                printf("blit encoder through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_NOCOPY_TEST")) {
                // A buffer made over the caller's memory (newBufferWithBytesNoCopy): the plug-in copies what the caller wrote into it before a command buffer runs, and what the
                // GPU wrote comes back after it. The caller may give the memory up before the buffer is gone (the window server's compositor does that with the client storage
                // of an image), and the copy of memory that is not there any more took the window server down on the RX 7800 XT. Three cases: the memory is there (the bytes of
                // the caller must arrive), the memory is there but cannot be read (the caller protected it against every access), and the memory is a hole (the caller unmapped
                // it). In the last two the copy must be skipped and the process must stay alive.
                id<MTLDevice> d = (id<MTLDevice>)r;
                id<MTLCommandQueue> q = [d newCommandQueue];
                const size_t len = 4096;
                int fails = 0;
                #define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)
                // 1. the memory is there: the bytes of the caller must arrive in the buffer of the plug-in
                {
                    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                    if (p == MAP_FAILED) { printf("mmap failed\n"); return 110; }
                    for (size_t i = 0; i < len; i++) ((uint8_t *)p)[i] = (uint8_t)(i * 7 + 3);
                    id<MTLBuffer> b = [d newBufferWithBytesNoCopy:p length:len options:0 deallocator:^(void *mem, NSUInteger n) { munmap(mem, n); }];
                    id<MTLBuffer> out = [d newBufferWithLength:len options:MTLResourceStorageModeShared];
                    if (!b || !out) { printf("no buffer\n"); return 111; }
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                    [be copyFromBuffer:b sourceOffset:0 toBuffer:out destinationOffset:0 size:len];
                    [be endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    const uint8_t *o = out.contents;
                    int bad = 0;
                    for (size_t i = 0; i < len; i++) if (o[i] != (uint8_t)(i * 7 + 3)) bad++;
                    printf("the memory of the caller is there: status %ld, %d of %zu bytes wrong\n", (long)cb.status, bad, len);
                    CHECK(bad == 0, "the bytes of the caller did not arrive in the buffer of the plug-in");
                    CHECK(cb.status == MTLCommandBufferStatusCompleted, "the command buffer did not finish");
                    b = nil;
                    @autoreleasepool { }
                    printf("the buffer is gone: the deallocator of the caller unmapped the memory\n");
                }
                // 2. the memory is there but cannot be read: the caller protected it against every access, and a copy of it would take the process down
                {
                    void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                    if (p == MAP_FAILED) { printf("mmap failed\n"); return 112; }
                    id<MTLBuffer> b = [d newBufferWithBytesNoCopy:p length:len options:0 deallocator:^(void *mem, NSUInteger n) { munmap(mem, n); }];
                    if (!b) { printf("no buffer\n"); return 113; }
                    mprotect(p, len, PROT_NONE);
                    id<MTLBuffer> out = [d newBufferWithLength:len options:MTLResourceStorageModeShared];
                    if (out.contents) memset(out.contents, 0x5a, len);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                    [be copyFromBuffer:b sourceOffset:0 toBuffer:out destinationOffset:0 size:len];
                    [be endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    printf("the memory of the caller cannot be read: status %ld, error %s\n", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                    CHECK(cb.status == MTLCommandBufferStatusError, "inaccessible no-copy buffer must fail closed");
                    CHECK(b.contents == NULL, "inaccessible no-copy buffer must revoke contents");
                    b = nil;
                    @autoreleasepool { }
                }
                // 3. the memory is a hole: the caller unmapped it, and the page above it is a guard, so that the hole cannot be given to somebody else
                {
                    void *p = mmap(NULL, len * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
                    if (p == MAP_FAILED) { printf("mmap failed\n"); return 114; }
                    void *guard = (uint8_t *)p + len;
                    id<MTLBuffer> out = [d newBufferWithLength:len options:MTLResourceStorageModeShared];       // before the hole: an allocation of the same size would take it
                    if (out.contents) memset(out.contents, 0x5a, len);
                    id<MTLBuffer> b = [d newBufferWithBytesNoCopy:p length:len options:0 deallocator:^(void *mem, NSUInteger n) { munmap(mem, n); }];
                    if (!b) { printf("no buffer\n"); return 115; }
                    munmap(p, len);
                    mprotect(guard, len, PROT_NONE);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
                    [be copyFromBuffer:b sourceOffset:0 toBuffer:out destinationOffset:0 size:len];
                    [be endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    printf("the memory of the caller is a hole: status %ld, error %s\n", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                    CHECK(cb.status == MTLCommandBufferStatusError, "unmapped no-copy buffer must fail closed");
                    CHECK(b.contents == NULL, "unmapped no-copy buffer must revoke contents");
                    b = nil;
                    @autoreleasepool { }
                }
                printf("the buffers over the caller's memory through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_RASTER_TEST")) {
                // Passes without draws (the clears must still happen, on a plain texture and on an IOSurface-backed one), indexed draws (uint16 with an index buffer offset and a base
                // vertex, and uint32) and culling (mesa-bridge/test/vk_quad.metal; its quad winds counter-clockwise on the screen, so with Metal's default of clockwise front faces
                // cullMode back must hide it, cullMode front show it, and setFrontFacingWinding: counter-clockwise swaps that).
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_RASTER_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 90; }
                MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
                vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
                vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
                vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
                vd.layouts[0].stride = 32;
                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.vertexFunction = [lib newFunctionWithName:@"quad_vertex"];
                pd.fragmentFunction = [lib newFunctionWithName:@"quad_fragment"];
                pd.vertexDescriptor = vd;
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                id<MTLRenderPipelineState> rps = [d newRenderPipelineStateWithDescriptor:pd error:&e];
                if (!rps) { printf("no pipeline: %s\n", e.localizedDescription.UTF8String); return 91; }
                MTLTextureDescriptor *st = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO];
                id<MTLTexture> tex = [d newTextureWithDescriptor:st];
                const uint8_t texels[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
                [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
                sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
                id<MTLSamplerState> smp = [d newSamplerStateWithDescriptor:sd];
                id<MTLCommandQueue> q = [d newCommandQueue];
                MTLTextureDescriptor *tt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
                tt.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                int fails = 0;
                #define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)
                // 1. clears without draws
                {
                    id<MTLTexture> t1 = [d newTextureWithDescriptor:tt];
                    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @('RGBA')});
                    IOSurfaceLock(surf, 0, NULL); memset(IOSurfaceGetBaseAddress(surf), 0x7f, IOSurfaceGetAllocSize(surf)); IOSurfaceUnlock(surf, 0, NULL);
                    id<MTLTexture> t2 = [d newTextureWithDescriptor:tt iosurface:surf plane:0];
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = t1; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1.0);
                    rpd.colorAttachments[1].texture = t2; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[1].clearColor = MTLClearColorMake(1, 0, 0, 1);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    uint8_t px[4];
                    [t1 getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(5, 7, 1, 1) mipmapLevel:0];
                    printf("clear without draws, texture: %u %u %u %u (want 64 128 191 255), status %ld\n", px[0], px[1], px[2], px[3], (long)cb.status);
                    CHECK(abs(px[0] - 64) < 3 && abs(px[1] - 128) < 3 && abs(px[2] - 191) < 3 && px[3] == 255, "the clear of a pass without draws did not happen");
                    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
                    const uint8_t *sp = (uint8_t *)IOSurfaceGetBaseAddress(surf) + 20 * IOSurfaceGetBytesPerRow(surf) + 9 * 4;
                    printf("clear without draws, IOSurface-backed attachment: %u %u %u %u (want 255 0 0 255)\n", sp[0], sp[1], sp[2], sp[3]);
                    CHECK(sp[0] == 255 && sp[1] == 0 && sp[2] == 0 && sp[3] == 255, "the IOSurface did not get the clear");
                    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                }
                typedef struct { float pos[2], uv[2], color[4]; } V;
                #define VTX(x, y, u, v) {{x, y}, {u, v}, {1, 1, 1, 1}}
                const V tl = VTX(-1, 1, 0, 0), tr = VTX(1, 1, 1, 0), bl = VTX(-1, -1, 0, 1), br = VTX(1, -1, 1, 1);
                const V dummy = VTX(0, 0, 0, 0);
                // 2. indexed draws: vertices [dummy, TL, TR, BL, BR], indices relative to baseVertex 1, 8 bytes of padding before them in the index buffer
                {
                    const V verts[5] = {dummy, tl, tr, bl, br};
                    id<MTLBuffer> vb = [d newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
                    const uint16_t idx16[4 + 6] = {9, 9, 9, 9, 0, 2, 1, 1, 2, 3};
                    const uint32_t idx32[2 + 6] = {9, 9, 0, 2, 1, 1, 2, 3};
                    id<MTLBuffer> ib16 = [d newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
                    id<MTLBuffer> ib32 = [d newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];
                    for (int v32 = 0; v32 < 2; v32++) {
                        id<MTLTexture> target = [d newTextureWithDescriptor:tt];
                        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                        rpd.colorAttachments[0].texture = target; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
                        id<MTLCommandBuffer> cb = [q commandBuffer];
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        [enc setRenderPipelineState:rps];
                        [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                        [enc setVertexBuffer:vb offset:0 atIndex:0];
                        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:v32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16 indexBuffer:v32 ? ib32 : ib16
                                 indexBufferOffset:v32 ? 8 : 8 instanceCount:1 baseVertex:1 baseInstance:0];
                        [enc endEncoding];
                        [cb commit]; [cb waitUntilCompleted];
                        uint8_t px[32 * 32 * 4];
                        [target getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
                        const struct { int x, y; uint8_t want[4]; } pr[] = {{8, 8, {255, 0, 0, 255}}, {24, 8, {0, 255, 0, 255}}, {8, 24, {0, 0, 255, 255}}, {24, 24, {255, 255, 255, 255}}};
                        int bad = 0;
                        for (int i = 0; i < 4; i++) { const uint8_t *p = px + (pr[i].y * 32 + pr[i].x) * 4; for (int c = 0; c < 4; c++) if (p[c] != pr[i].want[c]) bad++; }
                        printf("indexed draw, %s indices at offset 8, base vertex 1: status %ld, %d values wrong\n", v32 ? "uint32" : "uint16", (long)cb.status, bad);
                        CHECK(bad == 0 && cb.status == MTLCommandBufferStatusCompleted, "indexed draw (%s)", v32 ? "uint32" : "uint16");
                    }
                }
                // 3. culling, non-indexed: a quad of two counter-clockwise triangles
                {
                    const V quad[6] = {tl, bl, tr, tr, bl, br};
                    id<MTLBuffer> vb = [d newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
                    const struct { MTLCullMode cull; MTLWinding w; int drawn; const char *what; } cases[] = {
                        {MTLCullModeNone, MTLWindingClockwise, 1, "no culling"}, {MTLCullModeBack, MTLWindingClockwise, 0, "cull back, clockwise front (the quad is counter-clockwise)"},
                        {MTLCullModeFront, MTLWindingClockwise, 1, "cull front, clockwise front"}, {MTLCullModeBack, MTLWindingCounterClockwise, 1, "cull back, counter-clockwise front"},
                        {MTLCullModeFront, MTLWindingCounterClockwise, 0, "cull front, counter-clockwise front"}};
                    for (unsigned c = 0; c < 5; c++) {
                        id<MTLTexture> target = [d newTextureWithDescriptor:tt];
                        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                        rpd.colorAttachments[0].texture = target; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
                        id<MTLCommandBuffer> cb = [q commandBuffer];
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        [enc setRenderPipelineState:rps];
                        [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                        [enc setVertexBuffer:vb offset:0 atIndex:0];
                        [enc setCullMode:cases[c].cull]; [enc setFrontFacingWinding:cases[c].w];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        [enc endEncoding];
                        [cb commit]; [cb waitUntilCompleted];
                        uint8_t px[4];
                        [target getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(8, 8, 1, 1) mipmapLevel:0];
                        const int drawn = px[3] != 0;
                        printf("culling, %s: %s (want %s)\n", cases[c].what, drawn ? "drawn" : "hidden", cases[c].drawn ? "drawn" : "hidden");
                        CHECK(drawn == cases[c].drawn, "culling: %s", cases[c].what);
                    }
                }
                printf("clear-only passes, indexed draws and culling through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_LOADSTORE_TEST")) {
                // Load and store actions (mesa-bridge/test/vk_quad.metal). A "dirty rectangle" update: a target cleared to blue in one pass is drawn into red with a scissor rectangle in a
                // later pass with MTLLoadActionLoad, in another command buffer and in the same one; what is outside the rectangle must stay blue. The same on an IOSurface-backed target
                // whose surface the CPU changed between the two command buffers (the CPU's pixel must survive outside the rectangle). Store action don't care: only that the command buffer
                // completes is checked (the contents are undefined in Metal's terms, and a zero-copy surface holds the draw).
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_LOADSTORE_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 95; }
                MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
                vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
                vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
                vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 16; vd.attributes[2].bufferIndex = 0;
                vd.layouts[0].stride = 32;
                MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                pd.vertexFunction = [lib newFunctionWithName:@"quad_vertex"];
                pd.fragmentFunction = [lib newFunctionWithName:@"quad_fragment"];
                pd.vertexDescriptor = vd;
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                id<MTLRenderPipelineState> rps = [d newRenderPipelineStateWithDescriptor:pd error:&e];
                if (!rps) { printf("no pipeline: %s\n", e.localizedDescription.UTF8String); return 96; }
                MTLTextureDescriptor *st = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO];
                id<MTLTexture> tex = [d newTextureWithDescriptor:st];
                const uint8_t texels[4][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}, {255, 255, 255, 255}};
                [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];      // texel (0,0) is red
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
                sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
                id<MTLSamplerState> smp = [d newSamplerStateWithDescriptor:sd];
                typedef struct { float pos[2], uv[2], color[4]; } V;
                #define RV(x, y) {{x, y}, {0.1f, 0.1f}, {1, 1, 1, 1}}
                const V quad[6] = {RV(-1, 1), RV(-1, -1), RV(1, 1), RV(1, 1), RV(-1, -1), RV(1, -1)};      // the whole target, every pixel samples the red texel
                id<MTLBuffer> vb = [d newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
                id<MTLCommandQueue> q = [d newCommandQueue];
                MTLTextureDescriptor *tt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
                tt.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                int fails = 0;
                #define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)
                // one pass on `enc`'s command buffer: load/store/clear as given, optionally a red scissored draw
                id (^pass)(id<MTLCommandBuffer>, id<MTLTexture>, MTLLoadAction, MTLStoreAction, double, double, double, int) =
                    ^id(id<MTLCommandBuffer> cb, id<MTLTexture> target, MTLLoadAction la, MTLStoreAction sa, double cr, double cg, double cb2, int draw) {
                        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                        rpd.colorAttachments[0].texture = target; rpd.colorAttachments[0].loadAction = la; rpd.colorAttachments[0].storeAction = sa;
                        rpd.colorAttachments[0].clearColor = MTLClearColorMake(cr, cg, cb2, 1);
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        if (draw) {
                            [enc setRenderPipelineState:rps];
                            [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                            [enc setVertexBuffer:vb offset:0 atIndex:0];
                            [enc setScissorRect:(MTLScissorRect){4, 4, 8, 8}];
                            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        }
                        [enc endEncoding];
                        return nil;
                    };
                #define PIX(buf, x, y) ((buf) + ((y) * 32 + (x)) * 4)
                uint8_t px[32 * 32 * 4];
                // 1. two command buffers
                {
                    id<MTLTexture> t = [d newTextureWithDescriptor:tt];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    pass(cb, t, MTLLoadActionClear, MTLStoreActionStore, 0, 0, 1, 0);
                    [cb commit]; [cb waitUntilCompleted];
                    cb = [q commandBuffer];
                    pass(cb, t, MTLLoadActionLoad, MTLStoreActionStore, 0, 0, 0, 1);
                    [cb commit]; [cb waitUntilCompleted];
                    [t getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
                    printf("load in a second command buffer: inside the scissor %u %u %u, outside %u %u %u / %u %u %u\n", PIX(px, 6, 6)[0], PIX(px, 6, 6)[1], PIX(px, 6, 6)[2], PIX(px, 2, 2)[0], PIX(px, 2, 2)[1], PIX(px, 2, 2)[2], PIX(px, 20, 20)[0], PIX(px, 20, 20)[1], PIX(px, 20, 20)[2]);
                    CHECK(PIX(px, 6, 6)[0] == 255 && PIX(px, 6, 6)[2] == 0, "the scissored draw is missing");
                    CHECK(PIX(px, 2, 2)[2] == 255 && PIX(px, 20, 20)[2] == 255 && PIX(px, 12, 6)[2] == 255 && PIX(px, 3, 3)[2] == 255, "outside the scissor rectangle the blue was lost");
                }
                // 2. one command buffer, two passes
                {
                    id<MTLTexture> t = [d newTextureWithDescriptor:tt];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    pass(cb, t, MTLLoadActionClear, MTLStoreActionStore, 0, 0, 1, 0);
                    pass(cb, t, MTLLoadActionLoad, MTLStoreActionStore, 0, 0, 0, 1);
                    [cb commit]; [cb waitUntilCompleted];
                    [t getBytes:px bytesPerRow:128 fromRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0];
                    printf("load in the same command buffer: inside %u %u %u, outside %u %u %u\n", PIX(px, 6, 6)[0], PIX(px, 6, 6)[1], PIX(px, 6, 6)[2], PIX(px, 20, 20)[0], PIX(px, 20, 20)[1], PIX(px, 20, 20)[2]);
                    CHECK(PIX(px, 6, 6)[0] == 255 && PIX(px, 6, 6)[2] == 0 && PIX(px, 20, 20)[2] == 255, "two passes in one command buffer");
                }
                // 3. IOSurface target changed by the CPU between two command buffers
                {
                    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @('RGBA')});
                    id<MTLTexture> t = [d newTextureWithDescriptor:tt iosurface:surf plane:0];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    pass(cb, t, MTLLoadActionClear, MTLStoreActionStore, 0, 1, 0, 0);
                    [cb commit]; [cb waitUntilCompleted];
                    IOSurfaceLock(surf, 0, NULL);                  // the application draws a white pixel at (25,25)
                    uint8_t *sb = IOSurfaceGetBaseAddress(surf) + 25 * IOSurfaceGetBytesPerRow(surf) + 25 * 4;
                    sb[0] = sb[1] = sb[2] = sb[3] = 255;
                    IOSurfaceUnlock(surf, 0, NULL);
                    cb = [q commandBuffer];
                    pass(cb, t, MTLLoadActionLoad, MTLStoreActionStore, 0, 0, 0, 1);
                    [cb commit]; [cb waitUntilCompleted];
                    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
                    const uint8_t *base = IOSurfaceGetBaseAddress(surf);
                    const size_t pitch = IOSurfaceGetBytesPerRow(surf);
                    const uint8_t *in = base + 6 * pitch + 6 * 4, *out = base + 20 * pitch + 20 * 4, *cpu = base + 25 * pitch + 25 * 4;
                    printf("IOSurface target: inside %u %u %u, outside %u %u %u, the CPU's pixel %u %u %u\n", in[0], in[1], in[2], out[0], out[1], out[2], cpu[0], cpu[1], cpu[2]);
                    CHECK(in[0] == 255 && in[1] == 0, "the draw is missing in the surface");
                    CHECK(out[1] == 255 && out[0] == 0, "the cleared green was lost outside the rectangle");
                    CHECK(cpu[0] == 255 && cpu[1] == 255 && cpu[2] == 255, "the pixel the CPU wrote between the passes was lost");
                    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                }
                // 4. store action don't care: the command buffer completes (the contents are undefined)
                {
                    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth: @32, (id)kIOSurfaceHeight: @32, (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @256, (id)kIOSurfacePixelFormat: @('RGBA')});
                    IOSurfaceLock(surf, 0, NULL); memset(IOSurfaceGetBaseAddress(surf), 0x7f, IOSurfaceGetAllocSize(surf)); IOSurfaceUnlock(surf, 0, NULL);
                    id<MTLTexture> t = [d newTextureWithDescriptor:tt iosurface:surf plane:0];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    pass(cb, t, MTLLoadActionClear, MTLStoreActionDontCare, 1, 0, 0, 1);
                    [cb commit]; [cb waitUntilCompleted];
                    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
                    const uint8_t *p0 = (uint8_t *)IOSurfaceGetBaseAddress(surf) + 6 * IOSurfaceGetBytesPerRow(surf) + 6 * 4;
                    // Metal leaves the contents undefined after a don't-care store. A zero-copy surface (the card draws straight into the surface's pages) holds the draw; a copied one keeps 0x7f. Both are right.
                    printf("store action don't care: the surface holds %u %u %u %u (0x7f = not written back, anything else = drawn in place), status %ld\n", p0[0], p0[1], p0[2], p0[3], (long)cb.status);
                    CHECK(cb.status == MTLCommandBufferStatusCompleted, "command buffer status");
                    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
                }
                printf("load and store actions through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_FC_TEST")) {
                // Function constants (mesa-bridge/test/vk_fc.metal): out[i] = i * mul (+ scale if use_add) (+ offset_c if it is defined) (+ the red of a texture when use_tex). Cases: constants by index;
                // by name, with scale left undefined and offset_c defined; and use_tex with a texture bound (a case without use_tex binds none: the texture argument does not exist then).
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_FC_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 100; }
                id<MTLCommandQueue> q = [d newCommandQueue];
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
                id<MTLTexture> tex = [d newTextureWithDescriptor:td];
                const uint8_t texel[4] = {51, 0, 0, 255};                  // red 0.2
                [tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:texel bytesPerRow:4];
                int fails = 0;
                for (int c = 0; c < 3; c++) {
                    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
                    int mul = c == 0 ? 3 : c == 1 ? 2 : 1;
                    bool use_add = c == 0, use_tex = c == 2;
                    float scale = 0.5f, offc = 10.0f;
                    if (c == 0) {                                          // by index
                        [cv setConstantValue:&mul type:MTLDataTypeInt atIndex:0]; [cv setConstantValue:&use_add type:MTLDataTypeBool atIndex:1];
                        [cv setConstantValue:&scale type:MTLDataTypeFloat atIndex:2]; [cv setConstantValue:&use_tex type:MTLDataTypeBool atIndex:4];
                    } else if (c == 1) {                                   // by name; scale is not given and use_add is false; offset_c is given
                        [cv setConstantValue:&mul type:MTLDataTypeInt withName:@"mul"]; [cv setConstantValue:&use_add type:MTLDataTypeBool withName:@"use_add"];
                        [cv setConstantValue:&offc type:MTLDataTypeFloat withName:@"offset_c"]; [cv setConstantValue:&use_tex type:MTLDataTypeBool withName:@"use_tex"];
                    } else {                                               // the texture argument exists
                        [cv setConstantValue:&mul type:MTLDataTypeInt atIndex:0]; [cv setConstantValue:&use_add type:MTLDataTypeBool atIndex:1]; [cv setConstantValue:&use_tex type:MTLDataTypeBool atIndex:4];
                    }
                    e = nil;
                    id<MTLFunction> fn = [lib newFunctionWithName:@"fc_kernel" constantValues:cv error:&e];
                    id<MTLComputePipelineState> pso = fn ? [d newComputePipelineStateWithFunction:fn error:&e] : nil;
                    printf("case %d: function %p, pipeline %p, error: %s\n", c, (__bridge void *)fn, (__bridge void *)pso, e ? e.localizedDescription.UTF8String : "none");
                    if (!pso) { fails++; continue; }
                    id<MTLBuffer> buf = [d newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
                    memset(buf.contents, 0xff, 64 * 4);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setBuffer:buf offset:0 atIndex:0];
                    if (use_tex) [enc setTexture:tex atIndex:0];
                    [enc dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    const float *o = buf.contents;
                    int bad = 0;
                    for (int i = 0; i < 64; i++) {
                        float want = (float)i * mul + (use_add ? scale : 0) + (c == 1 ? offc : 0) + (use_tex ? 0.2f : 0);
                        if (fabsf(o[i] - want) > 0.002f) { if (bad < 3) printf("  out[%d] = %f, want %f\n", i, o[i], want); bad++; }
                    }
                    printf("case %d: status %ld, error %s, %d of 64 values wrong (out[5] = %f)\n", c, (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none", bad, o[5]);
                    if (bad || cb.status != MTLCommandBufferStatusCompleted) fails++;
                }
                printf("function constants through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_FC_UNDECLARED_TEST")) return fcUndeclaredTest(r);
            if (getenv("RN_EVENT_TEST")) {
                // Shared events: the value and a listener, a command buffer that signals and one that waits (committed on another thread, released by the main thread), and a second process
                // that opens the event from its archived handle (this program run again with RN_EVENT_CHILD) and changes its value.
                id<MTLDevice> d = (id<MTLDevice>)r;
                if (getenv("RN_EVENT_CHILD")) {
                    NSData *arc = [NSData dataWithContentsOfFile:@(getenv("RN_EVENT_CHILD"))];
                    NSError *ce = nil;
                    MTLSharedEventHandle *h = [NSKeyedUnarchiver unarchivedObjectOfClass:[MTLSharedEventHandle class] fromData:arc error:&ce];
                    if (!h) { printf("child: cannot decode the handle: %s\n", ce.localizedDescription.UTF8String); return 3; }
                    id<MTLSharedEvent> ev = [d newSharedEventWithHandle:h];
                    if (!ev) { printf("child: no event from the handle\n"); return 4; }
                    printf("child: event value %llu, setting %llu\n", ev.signaledValue, ev.signaledValue + 100);
                    ev.signaledValue = ev.signaledValue + 100;
                    return 0;
                }
                int fails = 0;
                #define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)
                id<MTLSharedEvent> ev = [d newSharedEvent];
                if (!ev) { printf("no shared event\n"); return 110; }
                printf("shared event %p, class %s, value %llu\n", (__bridge void *)ev, class_getName(object_getClass(ev)), ev.signaledValue);
                CHECK(ev.signaledValue == 0, "initial value");
                ev.signaledValue = 5;
                CHECK(ev.signaledValue == 5, "set and read");
                // 1. listener
                {
                    dispatch_queue_t lq = dispatch_queue_create("listener", DISPATCH_QUEUE_SERIAL);
                    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:lq];
                    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
                    __block uint64_t seen = 0;
                    [ev notifyListener:listener atValue:7 block:^(id<MTLSharedEvent> e, uint64_t v) { seen = v; dispatch_semaphore_signal(sem); }];
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), dispatch_get_global_queue(0, 0), ^{ ev.signaledValue = 7; });
                    const long timedOut = dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
                    printf("listener at 7: %s, value seen %llu\n", timedOut ? "not called" : "called", seen);
                    CHECK(!timedOut && seen >= 7, "the listener was not called");
                    CHECK([ev waitUntilSignaledValue:7 timeoutMS:200], "wait for a value that is reached");
                    CHECK(![ev waitUntilSignaledValue:8 timeoutMS:100], "wait for a value that is not reached");
                }
                // 2. command buffers
                id<MTLCommandQueue> q = [d newCommandQueue];
                {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    [cb encodeSignalEvent:ev value:10];
                    [cb commit]; [cb waitUntilCompleted];
                    printf("encodeSignalEvent 10: value %llu, status %ld\n", ev.signaledValue, (long)cb.status);
                    CHECK(ev.signaledValue == 10 && cb.status == MTLCommandBufferStatusCompleted, "signal from a command buffer");
                    id<MTLBuffer> buf = [d newBufferWithLength:64 options:MTLResourceStorageModeShared];
                    memset(buf.contents, 0, 64);
                    id<MTLCommandBuffer> cb2 = [q commandBuffer];
                    [cb2 encodeWaitForEvent:ev value:11];
                    id<MTLBlitCommandEncoder> be = [cb2 blitCommandEncoder];
                    [be fillBuffer:buf range:NSMakeRange(0, 64) value:0xAB];
                    [be endEncoding];
                    [cb2 encodeSignalEvent:ev value:12];
                    dispatch_semaphore_t done = dispatch_semaphore_create(0);
                    dispatch_async(dispatch_get_global_queue(0, 0), ^{ [cb2 commit]; [cb2 waitUntilCompleted]; dispatch_semaphore_signal(done); });
                    usleep(300 * 1000);
                    const uint8_t before = ((uint8_t *)buf.contents)[0];
                    const uint64_t vbefore = ev.signaledValue;
                    ev.signaledValue = 11;
                    const long timedOut = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
                    printf("wait for 11: before the signal the buffer held %u and the event %llu; after: buffer %u, event %llu, status %ld\n", before, vbefore, ((uint8_t *)buf.contents)[0], ev.signaledValue, (long)cb2.status);
                    CHECK(!timedOut && before == 0 && vbefore == 10 && ((uint8_t *)buf.contents)[0] == 0xAB && ev.signaledValue == 12, "wait in a command buffer");
                }
                // 3. a second process
                {
                    ev.signaledValue = 1000;
                    MTLSharedEventHandle *h = [ev newSharedEventHandle];
                    NSError *ae = nil;
                    NSData *arc = [NSKeyedArchiver archivedDataWithRootObject:h requiringSecureCoding:YES error:&ae];
                    if (!arc) { printf("cannot archive the handle: %s\n", ae.localizedDescription.UTF8String); fails++; }
                    else {
                        NSString *path = [NSString stringWithFormat:@"/tmp/rnev-handle-%d", getpid()];
                        [arc writeToFile:path atomically:YES];
                        NSString *cmd = [NSString stringWithFormat:@"RN_EVENT_TEST=1 RN_EVENT_CHILD=%@ '%s' '%s' 2>&1 | grep child", path, argv[0], argv[1]];
                        printf("second process:\n"); fflush(stdout);
                        system(cmd.UTF8String);
                        printf("after the second process: value %llu (want 1100)\n", ev.signaledValue);
                        CHECK(ev.signaledValue == 1100, "the second process did not change the shared value");
                        [[NSFileManager defaultManager] removeItemAtPath:path error:nil];
                    }
                    // the same handle opened in this process
                    id<MTLSharedEvent> ev2 = [d newSharedEventWithHandle:[NSKeyedUnarchiver unarchivedObjectOfClass:[MTLSharedEventHandle class] fromData:arc error:nil]];
                    ev2.signaledValue = 2000;
                    CHECK(ev.signaledValue == 2000, "two objects of one event");
                }
                printf("events through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_VIEW_TEST")) {
                // Texture views and the other selectors the system frameworks reference (mesa-bridge/test/vk_texcopy.metal). texture_copy reads texture 0 and writes it to texture 1 with 1 added to
                // the red channel it sees. Read through a BGRA8 view of an RGBA8 texture, or through an RGBA8 view with swizzle (blue, green, red, alpha), the red it sees is the stored blue:
                // the output is (b + 1, g, r, a). Also a texture view of a view, an sRGB view, the refused views, a function made from a descriptor, and the calls that do nothing.
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_VIEW_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 120; }
                int fails = 0;
                #define CHECK(cond, ...) do { if (!(cond)) { printf("  FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)
                MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
                fd.name = @"texture_copy";
                id<MTLFunction> fn = [lib newFunctionWithDescriptor:fd error:&e];
                id<MTLComputePipelineState> pso = fn ? [d newComputePipelineStateWithFunction:fn error:&e] : nil;
                printf("newFunctionWithDescriptor: function %p, pipeline %p\n", (__bridge void *)fn, (__bridge void *)pso);
                CHECK(pso != nil, "no pipeline from a function made with a descriptor");
                if (!pso) return 121;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:20 height:12 mipmapped:NO];
                td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
                id<MTLTexture> base = [d newTextureWithDescriptor:td];
                uint8_t in[20 * 12 * 4];
                for (int i = 0; i < 20 * 12; i++) { in[i * 4] = (uint8_t)(i * 3); in[i * 4 + 1] = (uint8_t)(i * 5 + 1); in[i * 4 + 2] = (uint8_t)(i * 7 + 2); in[i * 4 + 3] = 255 - (uint8_t)i; }
                [base replaceRegion:MTLRegionMake2D(0, 0, 20, 12) mipmapLevel:0 withBytes:in bytesPerRow:80];
                id<MTLTexture> viewBGRA = [base newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
                id<MTLTexture> viewSwz = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)
                                                                    swizzle:(MTLTextureSwizzleChannels){MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleAlpha}];
                id<MTLTexture> viewSame = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
                id<MTLTexture> viewSrgb = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
                id<MTLTexture> viewOfView = [viewBGRA newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
                printf("views: bgra %p, swizzle %p, same %p, srgb %p, view of a view %p; parent of the first %p (base %p), pixel format %lu\n", (__bridge void *)viewBGRA, (__bridge void *)viewSwz, (__bridge void *)viewSame,
                       (__bridge void *)viewSrgb, (__bridge void *)viewOfView, (__bridge void *)viewBGRA.parentTexture, (__bridge void *)base, (unsigned long)viewBGRA.pixelFormat);
                CHECK(viewBGRA && viewSwz && viewSame && viewSrgb && viewOfView, "a view is missing");
                CHECK(viewBGRA.parentTexture == base && viewBGRA.pixelFormat == MTLPixelFormatBGRA8Unorm, "parentTexture or pixelFormat of a view");
                // refused: other texel size (RG32Float is 8 bytes, the texture 4), a level and slice range outside the texture, another texture type
                id<MTLTexture> bad1 = [base newTextureViewWithPixelFormat:MTLPixelFormatRG32Float];
                id<MTLTexture> bad2 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
                id<MTLTexture> bad3 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
                CHECK(!bad1 && !bad2 && !bad3, "a view that cannot exist was made (%p %p %p)", (__bridge void *)bad1, (__bridge void *)bad2, (__bridge void *)bad3);
                id<MTLCommandQueue> q = [d newCommandQueue];
                struct { id<MTLTexture> src; const char *what; int swapRB; } jobs[] = {{viewBGRA, "BGRA8 view", 1}, {viewSwz, "swizzled view", 1}, {viewSame, "RGBA8 view (same format)", 0}, {viewOfView, "view of a BGRA8 view", 0}};
                for (unsigned j = 0; j < 4; j++) {
                    MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:20 height:12 mipmapped:NO];
                    od.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                    id<MTLTexture> dst = [d newTextureWithDescriptor:od];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setTexture:jobs[j].src atIndex:0];
                    [enc setTexture:dst atIndex:1];
                    [enc dispatchThreads:MTLSizeMake(20, 12, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    uint8_t out[20 * 12 * 4];
                    [dst getBytes:out bytesPerRow:80 fromRegion:MTLRegionMake2D(0, 0, 20, 12) mipmapLevel:0];
                    int bad = 0;
                    for (int i = 0; i < 20 * 12; i++) {
                        // the kernel adds 1 to the red it sees, clamped: for a view that swaps red and blue the red it sees is the stored blue, and the output has the two swapped
                        const uint8_t r0 = in[i * 4], g0 = in[i * 4 + 1], b0 = in[i * 4 + 2], a0 = in[i * 4 + 3];
                        uint8_t want[4];
                        if (jobs[j].swapRB) { want[0] = b0 == 255 ? 255 : b0 + 1; want[1] = g0; want[2] = r0; }
                        else { want[0] = r0 == 255 ? 255 : r0 + 1; want[1] = g0; want[2] = b0; }
                        want[3] = a0;
                        if (memcmp(out + i * 4, want, 4)) { if (bad < 2) printf("  %s texel %d: got %u %u %u %u, want %u %u %u %u\n", jobs[j].what, i, out[i*4], out[i*4+1], out[i*4+2], out[i*4+3], want[0], want[1], want[2], want[3]); bad++; }
                    }
                    printf("%s read by a kernel: status %ld, %d of 240 texels wrong\n", jobs[j].what, (long)cb.status, bad);
                    CHECK(!bad && cb.status == MTLCommandBufferStatusCompleted, "%s", jobs[j].what);
                }
                // a render pass into a BGRA8 view of an RGBA8 texture: clear (1, 0, 0) is stored as bytes (0, 0, 255)
                {
                    MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
                    rd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
                    id<MTLTexture> rt = [d newTextureWithDescriptor:rd];
                    id<MTLTexture> rv = [rt newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = rv; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    uint8_t px[4];
                    [rt getBytes:px bytesPerRow:32 fromRegion:MTLRegionMake2D(3, 3, 1, 1) mipmapLevel:0];
                    printf("clear into a BGRA8 view: the RGBA8 texture holds %u %u %u %u (want 0 0 255 255), status %ld\n", px[0], px[1], px[2], px[3], (long)cb.status);
                    CHECK(px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255, "render target view");
                }
                // selectors that do nothing or answer simply
                {
                    MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
                    rd.usage = MTLTextureUsageRenderTarget;
                    id<MTLTexture> rt = [d newTextureWithDescriptor:rd];
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc setDepthClipMode:MTLDepthClipModeClip];
                    [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
                    [enc textureBarrier];
                    [enc endEncoding];
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    [ce setThreadgroupMemoryLength:64 atIndex:0];
                    [ce endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    id<MTLBuffer> b = [d newBufferWithLength:16 options:MTLResourceStorageModeShared];
                    printf("no-op selectors: status %ld; setOwnerWithIdentity %d, texture gpuResourceID %llu, swizzle of a view %lu\n", (long)cb.status, (int)[rt setOwnerWithIdentity:0], rt.gpuResourceID._impl, (unsigned long)viewSwz.swizzle.red);
                    CHECK(cb.status == MTLCommandBufferStatusCompleted && [b setOwnerWithIdentity:0] == 0 && viewSwz.swizzle.red == MTLTextureSwizzleBlue, "no-op selectors");
                }
                printf("texture views and selectors through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_FORMAT_TEST")) {
                // Pixel formats of the render path: a clear-only pass of (0.25, 0.5, 0.75, 1) into a texture of each format, read back as raw bytes and decoded.
                id<MTLDevice> d = (id<MTLDevice>)r;
                id<MTLCommandQueue> q = [d newCommandQueue];
                struct { MTLPixelFormat pf; const char *name; unsigned texel; } fm[] = {
                    {MTLPixelFormatRGBA8Unorm, "RGBA8Unorm", 4}, {MTLPixelFormatBGRA8Unorm, "BGRA8Unorm", 4}, {MTLPixelFormatRGBA16Float, "RGBA16Float", 8}, {MTLPixelFormatRG16Float, "RG16Float", 4},
                    {MTLPixelFormatRGB10A2Unorm, "RGB10A2Unorm", 4}, {MTLPixelFormatBGR10A2Unorm, "BGR10A2Unorm", 4}, {MTLPixelFormatRGBA16Unorm, "RGBA16Unorm", 8}, {MTLPixelFormatRG16Unorm, "RG16Unorm", 4},
                    {MTLPixelFormatR16Unorm, "R16Unorm", 2}, {MTLPixelFormatRGBA8Unorm_sRGB, "RGBA8Unorm_sRGB", 4}, {MTLPixelFormatR32Float, "R32Float", 4}};
                int fails = 0;
                for (unsigned i = 0; i < sizeof(fm) / sizeof(fm[0]); i++) {
                    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fm[i].pf width:4 height:4 mipmapped:NO];
                    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                    id<MTLTexture> t = [d newTextureWithDescriptor:td];
                    if (!t) { printf("%s: no texture\n", fm[i].name); fails++; continue; }
                    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpd.colorAttachments[0].texture = t; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 0.75, 1);
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    uint8_t px[16] = {0};
                    [t getBytes:px bytesPerRow:fm[i].texel * 4 fromRegion:MTLRegionMake2D(1, 1, 1, 1) mipmapLevel:0];
                    char desc[96] = "";
                    int ok = 0;
                    const uint16_t *h = (const uint16_t *)px; const uint32_t w0 = *(uint32_t *)px;
                    switch (fm[i].pf) {
                    case MTLPixelFormatRGBA8Unorm: snprintf(desc, sizeof(desc), "%u %u %u %u", px[0], px[1], px[2], px[3]); ok = abs(px[0] - 64) < 3 && abs(px[1] - 128) < 3 && abs(px[2] - 191) < 3 && px[3] == 255; break;
                    case MTLPixelFormatBGRA8Unorm: snprintf(desc, sizeof(desc), "b %u g %u r %u a %u", px[0], px[1], px[2], px[3]); ok = abs(px[2] - 64) < 3 && abs(px[1] - 128) < 3 && abs(px[0] - 191) < 3 && px[3] == 255; break;
                    case MTLPixelFormatRGBA8Unorm_sRGB: snprintf(desc, sizeof(desc), "%u %u %u %u (encoded)", px[0], px[1], px[2], px[3]); ok = px[0] > 100 && px[0] < 150 && px[3] == 255; break;
                    case MTLPixelFormatRGBA16Float: case MTLPixelFormatRG16Float: {
                        _Float16 a = *(const _Float16 *)&h[0], b = *(const _Float16 *)&h[1]; snprintf(desc, sizeof(desc), "%.3f %.3f", (double)a, (double)b); ok = fabs((double)a - 0.25) < 0.002 && fabs((double)b - 0.5) < 0.002; break; }
                    case MTLPixelFormatRGB10A2Unorm: snprintf(desc, sizeof(desc), "r %u g %u b %u a %u", w0 & 1023, (w0 >> 10) & 1023, (w0 >> 20) & 1023, w0 >> 30); ok = abs((int)(w0 & 1023) - 256) < 3 && abs((int)((w0 >> 10) & 1023) - 512) < 3 && abs((int)((w0 >> 20) & 1023) - 767) < 3 && (w0 >> 30) == 3; break;
                    case MTLPixelFormatBGR10A2Unorm: snprintf(desc, sizeof(desc), "b %u g %u r %u a %u", w0 & 1023, (w0 >> 10) & 1023, (w0 >> 20) & 1023, w0 >> 30); ok = abs((int)(w0 & 1023) - 767) < 3 && abs((int)((w0 >> 10) & 1023) - 512) < 3 && abs((int)((w0 >> 20) & 1023) - 256) < 3 && (w0 >> 30) == 3; break;
                    case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRG16Unorm: snprintf(desc, sizeof(desc), "%u %u", h[0], h[1]); ok = abs(h[0] - 16384) < 8 && abs(h[1] - 32768) < 8; break;
                    case MTLPixelFormatR16Unorm: snprintf(desc, sizeof(desc), "%u", h[0]); ok = abs(h[0] - 16384) < 8; break;
                    case MTLPixelFormatR32Float: snprintf(desc, sizeof(desc), "%.3f", (double)*(float *)px); ok = fabs(*(float *)px - 0.25) < 0.001; break;
                    default: break;
                    }
                    printf("%-16s %s status %ld: %s\n", fm[i].name, desc, (long)cb.status, ok ? "ok" : "FAIL");
                    if (!ok) fails++;
                }
                printf("pixel formats through Metal on RADV: %s\n", fails ? "FAILED" : "all checks passed");
                return fails ? 1 : 0;
            }
            if (getenv("RN_TEX_TEST")) {
                // Texture kernels from a .metallib (mesa-bridge/test/vk_texcopy.metal) through the official API: a 20 x 12 RGBA8 texture, a grid of 3 x 2 threadgroups of 8 x 8 (bigger
                // than the texture: the kernels check the bounds). texture_copy adds 1 to the red channel (storage image written without format), texture_sample copies through the
                // sampler written in the shader.
                id<MTLDevice> d = (id<MTLDevice>)r;
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_TEX_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                if (!lib) { printf("no library\n"); return 40; }
                id<MTLCommandQueue> q = [d newCommandQueue];
                int failures = 0;
                for (int job = 0; job < 4; job++) {
                    NSString *name = job % 2 ? @"texture_sample" : @"texture_copy";
                    const int exact = job >= 2;                      // dispatchThreads: a grid of exactly 20 x 12 threads, so the edge threadgroups are smaller
                    id<MTLFunction> fn = [lib newFunctionWithName:name];
                    e = nil;
                    id<MTLComputePipelineState> pso = fn ? [d newComputePipelineStateWithFunction:fn error:&e] : nil;
                    printf("%s (%s): pipeline %p, error: %s\n", name.UTF8String, exact ? "dispatchThreads" : "dispatchThreadgroups", (__bridge void *)pso, e ? e.localizedDescription.UTF8String : "none");
                    if (!pso) { failures++; continue; }
                    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:20 height:12 mipmapped:NO];
                    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                    id<MTLTexture> src = [d newTextureWithDescriptor:td], dst = [d newTextureWithDescriptor:td];
                    if (!src || !dst) { printf("%s: no textures\n", name.UTF8String); failures++; continue; }
                    uint8_t in[20 * 12 * 4], out[20 * 12 * 4];
                    for (int y = 0; y < 12; y++) for (int x = 0; x < 20; x++) {
                        uint8_t *px = in + (y * 20 + x) * 4;
                        px[0] = (uint8_t)(x * 13 + y * 7); px[1] = (uint8_t)(x * 5); px[2] = (uint8_t)(y * 17); px[3] = 255 - x;
                    }
                    in[0] = 255;                                   // the red clamp at the top
                    [src replaceRegion:MTLRegionMake2D(0, 0, 20, 12) mipmapLevel:0 withBytes:in bytesPerRow:20 * 4];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setTexture:src atIndex:0];
                    [enc setTexture:dst atIndex:1];
                    if (exact) [enc dispatchThreads:MTLSizeMake(20, 12, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    else [enc dispatchThreadgroups:MTLSizeMake(3, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                    [enc endEncoding];
                    [cb commit]; [cb waitUntilCompleted];
                    [dst getBytes:out bytesPerRow:20 * 4 fromRegion:MTLRegionMake2D(0, 0, 20, 12) mipmapLevel:0];
                    unsigned bad = 0;
                    const int add = [name isEqualToString:@"texture_copy"] ? 1 : 0;
                    for (int i = 0; i < 20 * 12; i++) {
                        int rr = in[i * 4] + add; if (rr > 255) rr = 255;
                        if (out[i * 4] != rr || out[i * 4 + 1] != in[i * 4 + 1] || out[i * 4 + 2] != in[i * 4 + 2] || out[i * 4 + 3] != in[i * 4 + 3]) { if (bad < 3) printf("  texel %d: got %u %u %u %u, want %d %u %u %u\n", i, out[i*4], out[i*4+1], out[i*4+2], out[i*4+3], rr, in[i*4+1], in[i*4+2], in[i*4+3]); bad++; }
                    }
                    printf("%s (%s) through Metal on RADV: status %ld, error %s, %u of 240 texels wrong\n", name.UTF8String, exact ? "dispatchThreads" : "dispatchThreadgroups", (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none", bad);
                    if (bad || cb.status != MTLCommandBufferStatusCompleted) failures++;
                }
                return failures;
            }
            if (getenv("RN_AIR_TEST")) {
                // A kernel from a .metallib through the official API, no SPIR-V hook: newLibraryWithData:error:, newFunctionWithName:, newComputePipelineStateWithFunction:error:.
                // With RN_AIR_FUNC the kernel is run like vk_dispatch.metal (buffer 0 = out, bytes at index 1 = add); without a translator the pipeline error is printed.
                id<MTLDevice> d = (id<MTLDevice>)r;
                if (simReplay && ![d.name containsString:@"SwiftShader"]) {
                    fprintf(stderr, "device \"%s\" is not the SwiftShader CPU ICD\n", d.name ? d.name.UTF8String : "(nil)");
                    return 2;
                }
                NSData *blob = [NSData dataWithContentsOfFile:@(getenv("RN_AIR_TEST"))];
                dispatch_data_t dd = dispatch_data_create(blob.bytes, blob.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                NSError *e = nil;
                id<MTLLibrary> lib = [d newLibraryWithData:dd error:&e];
                printf("library %p, %lu functions (%s)\n", (__bridge void *)lib, (unsigned long)lib.functionNames.count, e ? e.localizedDescription.UTF8String : "no error");
                if (!lib) return 30;
                const char *fname = getenv("RN_AIR_FUNC");
                NSString *want = fname ? @(fname) : nil;
                if (!want) for (NSString *n in lib.functionNames) { id<MTLFunction> f = [lib newFunctionWithName:n]; if (f.functionType == MTLFunctionTypeKernel) { want = n; break; } }
                id<MTLFunction> fn = [lib newFunctionWithName:want];
                printf("function %s -> %p type %ld\n", want.UTF8String, (__bridge void *)fn, fn ? (long)fn.functionType : -1L);
                if (!fn) return 31;
                if (sdf) return simSdfPixels(d, fn, sdf);
                if (getenv("RN_SIM_MASK_PSO")) {
                    if (fn.functionType != MTLFunctionTypeVertex) return 31;
                    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
                    pd.vertexFunction = fn;
                    pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
                    pd.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
                    e = nil;
                    id<MTLRenderPipelineState> rp = [d newRenderPipelineStateWithDescriptor:pd error:&e];
                    printf("vertex-only BGRA8/stencil8 %s: %s\n", want.UTF8String, e ? e.localizedDescription.UTF8String : (rp ? "created" : "nil"));
                    return !rp || e ? 32 : 0;
                }
                e = nil;
                id<MTLComputePipelineState> pso = [d newComputePipelineStateWithFunction:fn error:&e];
                printf("pipeline %p, error: %s\n", (__bridge void *)pso, e ? e.localizedDescription.UTF8String : "none");
                if (!pso || e) return 32;
                if (getenv("RN_SIM_SRGB_BLUR")) {
                    if (strcmp(fname, "VariableBlurrer::downsample")) { fprintf(stderr, "RN_SIM_SRGB_BLUR needs VariableBlurrer::downsample, not %s\n", fname); return 33; }
                    return simSrgbBlur(d, pso);
                }
                if (getenv("RN_SIM_ASTC_PIXELS")) {
                    if (strcmp(fname, "astc")) {
                        fprintf(stderr, "RN_SIM_ASTC_PIXELS needs astc, not %s\n", fname);
                        return 33;
                    }
                    return simAstcPixels(d, pso);
                }
                if (!fname || getenv("RN_AIR_PSO_ONLY")) return 0;
                if (getenv("RN_SIM_MIP_COPY_TEST")) {
                    // VariableBlurrer::fallbackCopy: texture(0) at x,y is written to texture(1) at x,y, level buffer(0) (int16). Nothing else is bound.
                    if (strcmp(fname, "VariableBlurrer::fallbackCopy")) { printf("RN_SIM_MIP_COPY_TEST needs VariableBlurrer::fallbackCopy\n"); return 33; }
                    id<MTLCommandQueue> mq = [d newCommandQueue];
                    MTLTextureDescriptor *std4 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
                    std4.usage = MTLTextureUsageShaderRead;
                    std4.storageMode = MTLStorageModeShared;
                    MTLTextureDescriptor *tgt8 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
                    tgt8.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
                    tgt8.storageMode = MTLStorageModeShared;
                    id<MTLTexture> msrc = [d newTextureWithDescriptor:std4];
                    id<MTLTexture> mdst = [d newTextureWithDescriptor:tgt8];
                    if (!mq || !msrc || !mdst) return 34;
                    uint8_t sp[4 * 4 * 4], dp0[8 * 8 * 4], dp1[4 * 4 * 4];
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++) {
                            uint8_t *p = sp + (y * 4 + x) * 4;
                            p[0] = x < 2 ? 255 : 0; p[1] = x < 2 ? 0 : 255; p[2] = 0; p[3] = 255;
                        }
                    memset(dp0, 7, sizeof(dp0));
                    memset(dp1, 0, sizeof(dp1));
                    [msrc replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:sp bytesPerRow:16];
                    [mdst replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:dp0 bytesPerRow:32];
                    [mdst replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 withBytes:dp1 bytesPerRow:16];
                    const int16_t lod = 1;
                    id<MTLCommandBuffer> mcb = [mq commandBuffer];
                    id<MTLComputeCommandEncoder> menc = [mcb computeCommandEncoder];
                    [menc setComputePipelineState:pso];
                    [menc setTexture:msrc atIndex:0];
                    [menc setTexture:mdst atIndex:1];
                    [menc setBytes:&lod length:sizeof(lod) atIndex:0];
                    [menc dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
                    [menc endEncoding];
                    [mcb commit];
                    [mcb waitUntilCompleted];
                    if (mcb.status != MTLCommandBufferStatusCompleted) { printf("RN_SIM_MIP_COPY_TEST: command buffer status %ld\n", (long)mcb.status); return 35; }
                    uint8_t out1[4 * 4 * 4], out0[8 * 8 * 4];
                    [mdst getBytes:out1 bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1];
                    [mdst getBytes:out0 bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
                    int badCopy = 0, badSentinel = 0;
                    for (int i = 0; i < 16; i++) if (memcmp(out1 + i * 4, sp + i * 4, 4)) badCopy++;
                    for (int i = 0; i < 8 * 8 * 4; i++) if (out0[i] != 7) badSentinel++;
                    printf("RN_SIM_MIP_COPY_TEST: mip1 pixels differing from source %d of 16, mip0 bytes changed %d of 256\n", badCopy, badSentinel);
                    return badCopy || badSentinel ? 36 : 0;
                }
                id<MTLCommandQueue> q = [d newCommandQueue];
                id<MTLBuffer> buf = [d newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
                uint32_t *p = buf.contents;
                for (int i = 0; i < 256; i++) p[i] = 0xdeadbeef;
                uint32_t add = 7;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:buf offset:0 atIndex:0];
                [enc setBytes:&add length:4 atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                unsigned bad = 0;
                for (uint32_t i = 0; i < 256; i++) if (p[i] != i * 3u + add) bad++;
                printf("AIR kernel through Metal on RADV: status %ld, %u of 256 values wrong\n", (long)cb.status, bad);
                return bad ? 1 : 0;
            }
            if (getenv("RN_COMPUTE_TEST")) {
                // The compute path through the official Metal API (RedNaviMTL/compute.m), on RADV: v[i] = i * 3 + 7 over 4 threadgroups of 64.
                id<MTLDevice> d = (id<MTLDevice>)r;
                id<MTLCommandQueue> q = [d newCommandQueue];
                id<MTLBuffer> buf = [d newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
                NSData *spv = [NSData dataWithBytes:vk_dispatch_spv length:vk_dispatch_spv_len];
                id<MTLComputePipelineState> pso = ((id (*)(id, SEL, NSData *, NSUInteger, NSUInteger))objc_msgSend)(d, sel_registerName("rn_newComputePipelineWithSPIRV:bufferCount:pushBytes:"), spv, 1, 4);
                printf("queue %p, buffer %p (length %lu), pipeline %p\n", (__bridge void *)q, (__bridge void *)buf, (unsigned long)buf.length, (__bridge void *)pso);
                if (!q || !buf || !pso) return 20;
                uint32_t *p = buf.contents;
                for (int i = 0; i < 256; i++) p[i] = 0xdeadbeef;
                uint32_t add = 7;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:buf offset:0 atIndex:0];
                [enc setBytes:&add length:4 atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                __block int completed = 0;
                [cb addCompletedHandler:^(id<MTLCommandBuffer> c) { completed = 1; }];
                [cb commit];
                [cb waitUntilCompleted];
                unsigned bad = 0;
                for (uint32_t i = 0; i < 256; i++) if (p[i] != i * 3u + add) bad++;
                printf("command buffer status %ld, completion handler %d, error %s\n", (long)cb.status, completed, cb.error ? cb.error.localizedDescription.UTF8String : "none");
                printf("compute through Metal on RADV: %u of 256 values wrong (v[255] = %u)\n", bad, p[255]);
                id<MTLBuffer> indirect = [d newBufferWithLength:16 options:MTLResourceStorageModeShared];
                if (!indirect) return 21;
                const MTLDispatchThreadgroupsIndirectArguments arguments = {{4, 1, 1}};
                memcpy((uint8_t *)indirect.contents + 4, &arguments, sizeof(arguments));
                memset(p, 0, 256 * sizeof(*p));
                cb = [q commandBuffer];
                enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:buf offset:0 atIndex:0];
                [enc setBytes:&add length:4 atIndex:1];
                [enc dispatchThreadgroupsWithIndirectBuffer:indirect indirectBufferOffset:4 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                unsigned indirectBad = 0;
                for (uint32_t i = 0; i < 256; i++) if (p[i] != i * 3u + add) indirectBad++;
                printf("indirect Metal compute: %u of 256 values wrong\n", indirectBad);
                if (indirectBad || cb.status != MTLCommandBufferStatusCompleted) return 22;
                // Two buffers with offsets, bound with -setBuffers:offsets:withRange:. A (2048 bytes) holds a[i] = i from byte 512 on, B (2048 bytes) is written from byte 1024 on:
                // B[256 + i] = A[128 + i] * 2 + 5 for i < 128 (two threadgroups); everything else of B must keep its marker.
                id<MTLBuffer> A = [d newBufferWithLength:2048 options:MTLResourceStorageModeShared];
                id<MTLBuffer> B = [d newBufferWithLength:2048 options:MTLResourceStorageModeShared];
                id<MTLComputePipelineState> pso2 = ((id (*)(id, SEL, NSData *, NSUInteger, NSUInteger))objc_msgSend)(d, sel_registerName("rn_newComputePipelineWithSPIRV:bufferCount:pushBytes:"),
                    [NSData dataWithBytes:vk_copy2_spv length:vk_copy2_spv_len], 2, 4);
                uint32_t *pa = A.contents, *pb = B.contents;
                for (int i = 0; i < 512; i++) { pa[i] = 0xaaaa0000u + i; pb[i] = 0xbbbbbbbb; }
                for (int i = 0; i < 128; i++) pa[128 + i] = i;
                uint32_t add2 = 5;
                id<MTLCommandBuffer> cb2 = [q commandBuffer];
                id<MTLComputeCommandEncoder> e2 = [cb2 computeCommandEncoder];
                [e2 setComputePipelineState:pso2];
                id<MTLBuffer> bl[2] = {A, B};
                NSUInteger ol[2] = {512, 1024};
                [e2 setBuffers:bl offsets:ol withRange:NSMakeRange(0, 2)];
                [e2 setBytes:&add2 length:4 atIndex:2];
                [e2 dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e2 endEncoding];
                [cb2 commit]; [cb2 waitUntilCompleted];
                unsigned bad2 = 0;
                for (int i = 0; i < 512; i++) {
                    uint32_t want = (i >= 256 && i < 384) ? (uint32_t)(i - 256) * 2u + add2 : 0xbbbbbbbbu;
                    if (pb[i] != want) bad2++;
                }
                printf("two buffers with offsets through setBuffers:offsets:withRange: status %ld: %u of 512 words wrong (B[256] = %u, B[383] = %u, B[384] = 0x%x)\n", (long)cb2.status, bad2, pb[256], pb[383], pb[384]);
                // An offset that is not a multiple of the alignment must fail the command buffer, not the kernel.
                id<MTLCommandBuffer> cb3 = [q commandBuffer];
                id<MTLComputeCommandEncoder> e3 = [cb3 computeCommandEncoder];
                [e3 setComputePipelineState:pso2];
                [e3 setBuffer:A offset:2 atIndex:0];
                [e3 setBuffer:B offset:0 atIndex:1];
                [e3 setBytes:&add2 length:4 atIndex:2];
                [e3 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [e3 endEncoding];
                [cb3 commit]; [cb3 waitUntilCompleted];
                printf("misaligned offset: status %ld (5 = error), error: %s\n", (long)cb3.status, cb3.error ? cb3.error.localizedDescription.UTF8String : "none");
                return (bad || bad2 || cb2.status != MTLCommandBufferStatusCompleted || cb3.status != MTLCommandBufferStatusError) ? 1 : 0;
            }
            // The command queue: the plug-in class answers nil to newCommandQueue*, so the implementation of MTLIOAccelDevice is called directly.
            SEL qs = sel_registerName("newCommandQueueWithDescriptor:");
            Method qm = class_getInstanceMethod(objc_getClass("MTLIOAccelDevice"), qs);
            if (qm && getenv("RN_QUEUE")) {
                id desc = [[objc_getClass("MTLCommandQueueDescriptor") alloc] init];
                fprintf(stderr, "--- newCommandQueueWithDescriptor: (MTLIOAccelDevice's own)\n");
                id q = ((id (*)(id, SEL, id))method_getImplementation(qm))(r, qs, desc);
                printf("queue -> %p class %s\n", (__bridge void *)q, q ? class_getName(object_getClass(q)) : "-");
            }
        }
    }
    return 0;
}
