// SPDX-License-Identifier: BSD-3-Clause
// Real Metal commands and IOSurfaces. Only the display consumer is simulated.
// The external adapter supplies a standalone test device with no display role.
#import "scanout_device.h"
#import <IOSurface/IOSurface.h>
#include "rn_dcn_render_target.h"
#include "rn_scanout_audit.h"
#include "scanout_rows.h"
#include <cstdio>
#include <cstring>
#include <vector>

@protocol DisplaySubmission
- (BOOL)commitAndWaitUntilSubmitted;
@end

namespace {
using namespace rn_dcn_scanout;
using Device = id<MTLDevice, RNScanoutTestDevice>;
using Stats = rn_m2v_target_stats;
constexpr unsigned W = 1920, H = 1080, Pitch = 4 * W, Bytes = Pitch * H;
constexpr auto Format = MTLPixelFormatBGRA8Unorm;
constexpr uint32_t BGRA = 0x42475241;
#define REQUIRE(test) do { if (!(test)) { fprintf(stderr, "scanout check failed at %d (%s)\n", __LINE__, #test); return false; } } while (0)

id<MTLRenderPipelineState> pipeline(Device device) {
    NSData *bytes = [NSData dataWithContentsOfFile:
        @"/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib"];
    if (!bytes) return nil;
    auto data = dispatch_data_create(bytes.bytes, bytes.length, nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithData:data error:&error];
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"ViewportToNDC"];
    desc.fragmentFunction = [lib newFunctionWithName:@"ColorFill"];
    desc.colorAttachments[0].pixelFormat = Format;
    auto state = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!state) fprintf(stderr, "CoreDisplay pipeline failed (%s)\n",
                       (error.localizedDescription ?: @"missing shader").UTF8String);
    return state;
}

// Distinct background and rectangle on each reuse. Touch both row boundaries
// and the first and last scanlines, including odd coordinates.
struct Pattern {
    uint32_t clear, fill;
    MTLScissorRect rect;

    explicit Pattern(unsigned frame)
        : clear(0xff000000u | (frame * 0x03070bu)), fill(clear ^ 0x00ffffffu),
          rect {frame % 2 ? 0u : 11u + frame, frame % 3 ? 0u : 7u + frame,
                W - 11u - frame, H - 7u - frame} {}

    bool verify(const void *memory) const {
        const auto *pixels = static_cast<const uint32_t *>(memory);
        REQUIRE(pixels);
        for (unsigned y = 0; y < H; ++y) {
            for (unsigned x = 0; x < W; ++x) {
                bool inside = x >= rect.x && x < rect.x + rect.width &&
                              y >= rect.y && y < rect.y + rect.height;
                uint32_t expected = inside ? fill : clear;
                uint32_t got = pixels[y * W + x];
                if (got != expected) {
                    fprintf(stderr, "pixel (%u,%u) got %08x expected %08x\n", x, y, got, expected);
                    return false;
                }
            }
        }
        return true;
    }
};

MTLClearColor color(uint32_t pixel) {
    return MTLClearColorMake(((pixel >> 16) & 255) / 255., ((pixel >> 8) & 255) / 255.,
                             (pixel & 255) / 255., 1.);
}

bool draw(id<MTLCommandQueue> queue, id<MTLRenderPipelineState> state,
          MTLRenderPassDescriptor *pass, const Pattern &pattern) {
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    REQUIRE(enc);
    [enc setRenderPipelineState:state];
    [enc setViewport:MTLViewport{0, 0, W, H, 0, 1}];
    [enc setScissorRect:pattern.rect];
    const float vertices[] = {-1,-1, 3,-1, -1,3};
    const float uv[] = {0,1, 2,1, 0,-1};
    const float identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    const auto c = color(pattern.fill);
    const float fill[] = {float(c.red), float(c.green), float(c.blue), 1};
    [enc setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
    [enc setVertexBytes:uv length:sizeof(uv) atIndex:1];
    [enc setVertexBytes:identity length:sizeof(identity) atIndex:2];
    [enc setFragmentBytes:fill length:sizeof(fill) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    BOOL submitted = [(id<DisplaySubmission>)cb commitAndWaitUntilSubmitted];
    [cb waitUntilCompleted];
    if (cb.error) fprintf(stderr, "draw failed (%s)\n", cb.error.localizedDescription.UTF8String);
    return submitted && cb.status == MTLCommandBufferStatusCompleted;
}

bool readBacking(id<MTLCommandQueue> queue, id<MTLBuffer> backing, id<MTLBuffer> readback,
                 const Pattern &pattern) {
    // Separate verification submission. A texture read could hide a shadow
    // image, so read the *original buffer* at offset zero, including every row.
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    REQUIRE(blit);
    [blit copyFromBuffer:backing sourceOffset:0 toBuffer:readback destinationOffset:0 size:Bytes];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    return pattern.verify(readback.contents);
}

bool checkHost(IOSurfaceRef surface, const Pattern &pattern, uint8_t *cpuSlot) {
    REQUIRE(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess);
    const auto *src = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surface));
    bool ok = src != nullptr;
    if (ok && cpuSlot) {
        // Exercise the Accel2 packed BGRA copy into aligned scratch, never BAR0.
        ok = rn_scanout::copyPackedRows(cpuSlot, Pitch, src, Pitch, Pitch, H);
        __asm__ volatile("sfence" ::: "memory");
    }
    if (ok) ok = pattern.verify(cpuSlot ? cpuSlot : src);
    return IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, nullptr) == kIOReturnSuccess && ok;
}

bool noCopies(const Stats &a, const Stats &b) {
    return a.implicit_bytes == b.implicit_bytes && a.over_copies == b.over_copies &&
           a.over_bytes == b.over_bytes && a.managed_bytes == b.managed_bytes &&
           a.synchronizations == b.synchronizations && a.blit_barriers == b.blit_barriers;
}

// The caller owns the pass. Leave the original IOSurface attachment in
// place unless both the final-pass contract and the slot lease are valid.
struct Ring {
    RenderTargets pool;
    id<MTLTexture> target[Queue::kMaxSlots + 1] = {};
    uint32_t front = 0, pending = 0;

    RenderLease select(MTLRenderPassDescriptor *pass, bool displayOnly, uint32_t extraBusy = 0) {
        auto color = pass.colorAttachments[0];
        id<MTLTexture> t = color.texture;
        IOSurfaceRef io = t.iosurface;
        if (!io || !displayOnly || t.width != W || t.height != H || t.iosurfacePlane ||
            IOSurfaceGetWidth(io) != W || IOSurfaceGetHeight(io) != H || IOSurfaceGetBytesPerRow(io) != Pitch ||
            pass.depthAttachment.texture || pass.stencilAttachment.texture || pass.rasterizationRateMap)
            return {};
        for (unsigned i = 1; i < 8; ++i)
            if (pass.colorAttachments[i].texture) return {};
        const auto sw = t.swizzle;
        bool identity = sw.red == MTLTextureSwizzleRed && sw.green == MTLTextureSwizzleGreen &&
                        sw.blue == MTLTextureSwizzleBlue && sw.alpha == MTLTextureSwizzleAlpha;
        RenderRequest request {IOSurfaceGetID(io), 1, W, H, Pitch, displayOnly,
            t.pixelFormat == Format && t.textureType == MTLTextureType2D && t.sampleCount == 1 &&
                t.mipmapLevelCount == 1 && t.arrayLength == 1 && !t.parentTexture && !t.buffer && identity &&
                IOSurfaceGetPixelFormat(io) == BGRA && !IOSurfaceGetPlaneCount(io),
            !color.resolveTexture && !color.level && !color.slice && !color.depthPlane &&
                !pass.renderTargetWidth && !pass.renderTargetHeight && pass.renderTargetArrayLength <= 1,
            color.loadAction == MTLLoadActionClear && color.storeAction == MTLStoreActionStore};
        auto lease = pool.begin(request, busyMask(front, pending) | extraBusy);
        if (lease) color.texture = target[lease.slot];
        return lease;
    }

    bool cancelBeforeEncoding(RenderLease lease, MTLRenderPassDescriptor *pass, id<MTLTexture> original) {
        if (!lease || lease.slot > Queue::kMaxSlots || pass.colorAttachments[0].texture != target[lease.slot] ||
            !pool.finish(lease, 0, false)) return false;
        pass.colorAttachments[0].texture = original;
        return true;
    }

    bool consume(RenderLease lease, uint32_t sid, unsigned frame) {
        REQUIRE(lease && lease.slot != front && lease.slot != pending);
        REQUIRE(pool.take(sid, frame) == lease.slot);
        front = pending;
        pending = lease.slot;
        return true;
    }
};

MTLRenderPassDescriptor *newPass(id<MTLTexture> original, const Pattern &pattern) {
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    auto color0 = pass.colorAttachments[0];
    color0.texture = original;
    color0.loadAction = MTLLoadActionClear;
    color0.storeAction = MTLStoreActionStore;
    color0.clearColor = color(pattern.clear);
    return pass;
}

bool run(Device device, IOSurfaceRef surface) {
    REQUIRE(device && surface && !device.hasUnifiedMemory);
    REQUIRE(IOSurfaceGetBytesPerRow(surface) == Pitch && IOSurfaceGetAllocSize(surface) >= Bytes);
    auto state = pipeline(device);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:Format width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> original = [device newTextureWithDescriptor:td iosurface:surface plane:0];
    id<MTLBuffer> readback = [device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
    REQUIRE(state && queue && original && readback.contents);
    std::vector<uint8_t> scratch(Bytes + 63);
    auto *cpuSlot = reinterpret_cast<uint8_t *>((uintptr_t(scratch.data()) + 63) & ~uintptr_t(63));
    const uint32_t sid = IOSurfaceGetID(surface);
    REQUIRE(sid && original.iosurface == surface);
    Ring ring;
    uint32_t available = 0;
    Stats start{}, ready{};
    REQUIRE([device sampleAfterIdle:&start]);
    auto initial = rn_scanout_commands();
    for (unsigned s = 1; s <= Queue::kMaxSlots; ++s) {
        id<MTLTexture> t = [device newLinearTarget:W height:H pitch:Pitch];
        if (!t) break;
        REQUIRE(t.pixelFormat == Format && t.width == W && t.height == H && t.sampleCount == 1 &&
                t.storageMode == MTLStorageModePrivate && t.buffer.storageMode == MTLStorageModePrivate &&
                t.bufferOffset == 0 && t.bufferBytesPerRow == Pitch && t.buffer.length == Bytes &&
                t.buffer.gpuAddress && !t.iosurface && !t.buffer.contents);
        for (unsigned i = 1; i < s; ++i) REQUIRE(t.buffer.gpuAddress != ring.target[i].buffer.gpuAddress);
        ring.target[s] = t;
        available |= 1u << s;
    }
    REQUIRE([device sampleAfterIdle:&ready] && noCopies(start, ready));
    REQUIRE(rn_scanout_commands().transfers == initial.transfers);
    const uint32_t all = busyMask(1, 2, 3);
    REQUIRE(ring.pool.configure(1, available, 0));
    constexpr unsigned controls = 12, burst = 60;
    unsigned direct = 0, cpu = 0, hostFrame = 0, verifiedFrames = 0;
    uint64_t transfers = 0, implicitBytes = 0;
    // First encounter, another reader, and a busy ring all force the ordinary
    // path. On the following frame a full clear safely re-enters the fast path.
    for (unsigned frame = 1; frame <= controls; ++frame) @autoreleasepool {
        Pattern pattern(frame);
        auto pass = newPass(original, pattern);
        const auto lease = ring.select(pass, frame != 5, frame == 9 ? all : 0);
        const uint32_t before = IOSurfaceGetSeed(surface);
        Stats pre{}, post{};
        REQUIRE([device sampleAfterIdle:&pre]);
        auto commands = rn_scanout_commands();
        bool done = draw(queue, state, pass, pattern);
        // Local consumer sequence only. No seed is forged on the IOSurface.
        if (lease) REQUIRE(ring.pool.finish(lease, frame, done));
        REQUIRE(done && [device sampleAfterIdle:&post] && post.submissions > pre.submissions);
        auto rendered = rn_scanout_commands();
        const uint32_t after = IOSurfaceGetSeed(surface);
        printf("frame=%u slot=%u vk_draw=%llu vk_dispatch=%llu vk_transfer=%llu implicit_B=%llu "
               "over_B=%llu managed_B=%llu sync=%llu blit_barriers=%llu seed_changed=%u\n",
               frame, lease.slot, rendered.draws - commands.draws, rendered.dispatches - commands.dispatches,
               rendered.transfers - commands.transfers, post.implicit_bytes - pre.implicit_bytes, post.over_bytes - pre.over_bytes,
               post.managed_bytes - pre.managed_bytes, post.synchronizations - pre.synchronizations,
               post.blit_barriers - pre.blit_barriers, before != after);
        REQUIRE(rendered.draws == commands.draws + 1);
        if (lease) {
            REQUIRE(rendered.transfers == commands.transfers && rendered.dispatches == commands.dispatches);
            REQUIRE(frame != 1 && frame != 5 && frame != 9);
            REQUIRE(ring.consume(lease, sid, frame));
            REQUIRE(before == after && noCopies(pre, post));
            REQUIRE(checkHost(surface, Pattern(hostFrame), nullptr));
            REQUIRE(readBacking(queue, ring.target[lease.slot].buffer, readback, pattern));
            Stats verified{};
            REQUIRE([device sampleAfterIdle:&verified] && verified.blit_barriers > post.blit_barriers);
            REQUIRE(rn_scanout_commands().transfers == rendered.transfers + 1);
            transfers += rendered.transfers - commands.transfers;
            implicitBytes += post.implicit_bytes - pre.implicit_bytes;
            ++verifiedFrames;
            ++direct;
        } else {
            REQUIRE(before != after && checkHost(surface, pattern, cpuSlot));
            REQUIRE(post.synchronizations > pre.synchronizations || post.over_bytes > pre.over_bytes);
            REQUIRE(rendered.transfers > commands.transfers);
            ring.pool.observe(sid);
            hostFrame = frame;
            ++cpu;
            REQUIRE(available == all);
            REQUIRE(frame == 1 || frame == 5 || frame == 9);
        }
    }
    REQUIRE(direct == 9 && cpu == 3);

    // A continuous run with no intervening validation, IOSurface locks or
    // readback commands. Check all three raw buffers only after the interval.
    unsigned last[Queue::kMaxSlots + 1] = {};
    const auto seed = IOSurfaceGetSeed(surface);
    REQUIRE([device sampleAfterIdle:&start]);
    initial = rn_scanout_commands();
    for (unsigned n = 1; n <= burst; ++n) @autoreleasepool {
        unsigned frame = controls + n;
        Pattern pattern(frame);
        auto pass = newPass(original, pattern);
        auto lease = ring.select(pass, true);
        REQUIRE(lease);
        bool done = draw(queue, state, pass, pattern);
        REQUIRE(ring.pool.finish(lease, frame, done));
        REQUIRE(done && ring.consume(lease, sid, frame));
        last[lease.slot] = frame;
        ++direct;
    }
    REQUIRE([device sampleAfterIdle:&ready]);
    auto end = rn_scanout_commands();
    printf("continuous=%u vk_draw=%llu vk_dispatch=%llu vk_transfer=%llu implicit_B=%llu sync=%llu\n",
           burst, end.draws - initial.draws, end.dispatches - initial.dispatches,
           end.transfers - initial.transfers, ready.implicit_bytes - start.implicit_bytes,
           ready.synchronizations - start.synchronizations);
    REQUIRE(end.draws == initial.draws + burst && end.dispatches == initial.dispatches);
    REQUIRE(end.transfers == initial.transfers && noCopies(start, ready));
    REQUIRE(IOSurfaceGetSeed(surface) == seed && checkHost(surface, Pattern(hostFrame), nullptr));
    transfers += end.transfers - initial.transfers;
    implicitBytes += ready.implicit_bytes - start.implicit_bytes;
    for (unsigned s = 1; s <= Queue::kMaxSlots; ++s) {
        REQUIRE(last[s] > controls + burst - Queue::kMaxSlots);
        REQUIRE(readBacking(queue, ring.target[s].buffer, readback, Pattern(last[s])));
        ++verifiedFrames;
    }
    REQUIRE(rn_scanout_commands().transfers == end.transfers + Queue::kMaxSlots);

    // Veto the next lease before encoding. The original pass must regenerate
    // the full CPU frame, even after many frames with stale host pixels.
    Pattern fallback(controls + burst + 1);
    auto pass = newPass(original, fallback);
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    REQUIRE(!ring.select(pass, true) && pass.colorAttachments[0].texture == original);
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    auto lease = ring.select(pass, true);
    REQUIRE(ring.cancelBeforeEncoding(lease, pass, original));
    REQUIRE(!ring.pool.take(sid, 0) && pass.colorAttachments[0].texture == original);
    auto cancelled = rn_scanout_commands();
    REQUIRE(draw(queue, state, pass, fallback) && IOSurfaceGetSeed(surface) != seed);
    REQUIRE(checkHost(surface, fallback, cpuSlot));
    REQUIRE(rn_scanout_commands().transfers > cancelled.transfers);
    printf("cancelled_before_encoding=1 cpu_redraw=1 vk_transfer=%llu\n",
           rn_scanout_commands().transfers - cancelled.transfers);
    ++cpu;
    printf("PASS RX 7600 offscreen BGRA8 %ux%u pitch=%u slots=3 direct=%u cpu_fallback=%u "
           "direct_vk_transfers=%llu direct_implicit_B=%llu verified_raw=%u "
           "verification_readback_bytes=%u cpu_scratch_bytes=%u\n",
           W, H, Pitch, direct, cpu, transfers, implicitBytes, verifiedFrames,
           verifiedFrames * Bytes, cpu * Bytes);
    return true;
}
} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 4 || strcmp(argv[1], "--rx7600")) return 2;
        NSDictionary *props = @{(id)kIOSurfaceWidth:@(W), (id)kIOSurfaceHeight:@(H),
            (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfaceBytesPerRow:@(Pitch),
            (id)kIOSurfacePixelFormat:@(BGRA), (id)kIOSurfaceAllocSize:@(Bytes)};
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!surface) return 1;
        bool ok = run(rn_open_test_device(argv[2], argv[3]), surface);
        CFRelease(surface);
        return ok ? 0 : 1;
    }
}
