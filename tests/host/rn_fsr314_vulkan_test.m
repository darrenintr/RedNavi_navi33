// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
// GPU code used by the external adapter. Simulate its staging boundary only.
#import "RNFXVulkan.h"
#include <assert.h>
#include <dlfcn.h>
#include <math.h>
#include "rn_vk.h"
#include "metal_swiftshader_guard.h"

void rn_log(const char *message, ...) { (void)message; }

typedef struct {
    VkQueue queue;
    PFN_vkQueueSubmit submit;
} CPUQueue;
static VkResult submit(void *owner, VkCommandBuffer cmd, VkFence done) {
    CPUQueue *q = owner;
    VkSubmitInfo info = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount=1, .pCommandBuffers=&cmd};
    return q->submit(q->queue, 1, &info, done);
}

@interface FXGameTexture : NSObject
@property(nonatomic, strong) id device;
@property(nonatomic) MTLPixelFormat pixelFormat;
@property(nonatomic) NSUInteger width, height;
@property(nonatomic, strong) NSMutableData *bytes;
@end
@implementation FXGameTexture
- (NSUInteger)mipmapLevelCount { return 1; }
- (NSUInteger)sampleCount { return 1; }
- (MTLTextureType)textureType { return MTLTextureType2D; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLTextureUsage)usage { return MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; }
@end

@interface FXGameCommands : NSObject
@property(nonatomic, strong) id device;
@property(nonatomic, strong) NSMutableArray *pending;
@end
@implementation FXGameCommands
@end
@interface FXGameDevice : NSObject
@end
@implementation FXGameDevice
@end

static BOOL stage(id commands, const RNFXTransfer *t, NSUInteger n, BOOL (^work)(void)) {
    assert(n == 4);
    NSData *snapshot = [NSData dataWithBytes:t length:n*sizeof(*t)];
    FXGameCommands *cb = commands;
    [cb.pending addObject:[^BOOL{
        const RNFXTransfer *copy = snapshot.bytes;
        for (NSUInteger i=1; i<n; ++i) {
            FXGameTexture *texture = (id)copy[i].texture;
            assert(copy[i].length == texture.bytes.length);
            memcpy(copy[i].bytes, texture.bytes.bytes, copy[i].length);
        }
        if (!work()) return NO;
        FXGameTexture *out = (id)copy[0].texture;
        assert(copy[0].length == out.bytes.length);
        memcpy(out.bytes.mutableBytes, copy[0].bytes, copy[0].length);
        return YES;
    } copy]];
    return YES;
}

enum { W = 256, H = 128, X = 512, Y = 256 };
static FXGameTexture *texture(id device, MTLPixelFormat f, BOOL display) {
    FXGameTexture *tex = [FXGameTexture new];
    tex.device = device;
    tex.width = display ? X : W;
    tex.height = display ? Y : H;
    tex.pixelFormat = f;
    tex.bytes = [NSMutableData dataWithLength:tex.width * tex.height * (f == MTLPixelFormatRGBA16Float ? 8 : 4)];
    return tex;
}

static void run(const RNFXVKDevice *vk) {
    id<MTLDevice> device = (id)[FXGameDevice new];
    assert(RNFXAttachVulkan(device, vk, ^BOOL(id commands, const RNFXTransfer *t, NSUInteger n, BOOL (^work)(void)) {
        return stage(commands, t, n, work);
    }));
    assert(RNFXInstallRoutes(FXGameDevice.class, RNFXStandard | RNFXInterpolation,
        ^BOOL(id<MTLDevice> d) { return RNFXHasVulkan(d); }));
    assert([MTLFXTemporalScalerDescriptor supportsDevice:device]);
    assert([MTLFXFrameInterpolatorDescriptor supportsDevice:device]);
    MTLFXTemporalScalerDescriptor *sd = [MTLFXTemporalScalerDescriptor new];
    sd.inputWidth = W;
    sd.inputHeight = H;
    sd.outputWidth = X;
    sd.outputHeight = Y;
    sd.colorTextureFormat = sd.outputTextureFormat = MTLPixelFormatRGBA16Float;
    sd.depthTextureFormat = MTLPixelFormatDepth32Float;
    sd.motionTextureFormat = MTLPixelFormatRG16Float;
    sd.autoExposureEnabled = YES;
    id<MTLFXTemporalScaler> s = [sd newTemporalScalerWithDevice:device];
    assert(s && [s conformsToProtocol:@protocol(MTLFXTemporalScaler)]);
    sd.autoExposureEnabled = NO;
    assert(![sd newTemporalScalerWithDevice:device]);
    MTLFXFrameInterpolatorDescriptor *fd = [MTLFXFrameInterpolatorDescriptor new];
    fd.inputWidth = W;
    fd.inputHeight = H;
    fd.outputWidth = X;
    fd.outputHeight = Y;
    fd.colorTextureFormat = fd.outputTextureFormat = sd.outputTextureFormat;
    fd.depthTextureFormat = sd.depthTextureFormat;
    fd.motionTextureFormat = sd.motionTextureFormat;
    fd.scaler = s;
    id<MTLFXFrameInterpolator> fi = [fd newFrameInterpolatorWithDevice:device];
    assert(fi && [fi conformsToProtocol:@protocol(MTLFXFrameInterpolator)]);
    fd.uiTextureFormat = MTLPixelFormatRGBA8Unorm;
    assert(![fd newFrameInterpolatorWithDevice:device]);
    FXGameTexture *color = texture(device, sd.colorTextureFormat, NO);
    FXGameTexture *depth = texture(device, sd.depthTextureFormat, NO);
    FXGameTexture *motion = texture(device, sd.motionTextureFormat, NO);
    FXGameTexture *out = texture(device, fd.outputTextureFormat, YES);
    fi.outputTexture = (id)out;
    s.colorTexture = (id)color;
    fi.depthTexture = s.depthTexture = (id)depth;
    fi.motionTexture = s.motionTexture = (id)motion;
    fi.nearPlane = .1f;
    fi.farPlane = 1000;
    fi.fieldOfView = 60;
    fi.deltaTime = 1.f/60;
    fi.depthReversed = s.depthReversed = YES;
    for (unsigned frame=0; frame<9; ++frame) @autoreleasepool {
        FXGameCommands *cb = [FXGameCommands new];
        cb.device = device;
        cb.pending = [NSMutableArray new];
        FXGameTexture *real = texture(device, sd.outputTextureFormat, YES);
        s.outputTexture = (id)real;
        s.reset = fi.shouldResetHistory = frame == 0 || frame == 8;
        fi.prevColorTexture = fi.colorTexture;
        fi.colorTexture = s.outputTexture;
        int edge = frame == 8 ? 80 : 112 + frame*4;
        __fp16 *rgb = color.bytes.mutableBytes, *mv = motion.bytes.mutableBytes;
        float *z = depth.bytes.mutableBytes;
        for (int i=0; i<W*H; ++i) {
            int x = i%W;
            rgb[4*i] = x < edge ? .85f : .08f;
            rgb[4*i+1] = .15f + ((x-edge + i/W + 512) % 15)*.012f;
            rgb[4*i+2] = x < edge ? .08f : .85f;
            rgb[4*i+3] = 1;
            z[i] = .5f;
            mv[i*2] = -4;
        }
        memset(out.bytes.mutableBytes, 0xff, out.bytes.length);
        [s encodeToCommandBuffer:(id)cb];
        [fi encodeToCommandBuffer:(id)cb];
        assert(cb.pending.count == 2 && *(uint32_t *)out.bytes.bytes == UINT32_MAX);
        for (BOOL (^work)(void) in cb.pending) assert(work());
        [cb.pending removeAllObjects];
        unsigned a = 0, b = 0;
        const __fp16 *p = real.bytes.bytes, *q = out.bytes.bytes;
        for (int i=0; i<X*Y; ++i) {
            for (unsigned c=0; c<3; ++c) assert(isfinite((float)p[i*4+c]) && isfinite((float)q[i*4+c]));
            a += p[i*4] > p[i*4+2];
            b += q[i*4] > q[i*4+2];
        }
        printf("M2V FX frame %u reset %d upscaled edge %.3f generated edge %.3f\n",
               frame, s.reset, (double)a/Y, (double)b/Y);
        assert(fabs((double)a/Y - 2*edge) < 1.5);
        if (s.reset) assert(a == b);
        if (frame >= 5 && frame <= 7) assert(fabs((double)b/Y - (2*edge-4)) < 1.5);
    }
}

int main(void) {
    setlinebuf(stdout);
    const char *dir = getenv("RN_VK_DIR");
    if (!rn_test_swiftshader_dir(dir)) return 2;
    char library[PATH_MAX];
    snprintf(library, sizeof(library), "%s/libvulkan_radeon.dylib", dir);
    void *lib = dlopen(library, RTLD_LOCAL | RTLD_NOW);
    assert(lib);
    PFN_vkGetInstanceProcAddr get = dlsym(lib, "vk_icdGetInstanceProcAddr");
    assert(get);
    VkInstance instance = VK_NULL_HANDLE;
#define INSTANCE(name) ((PFN_vk##name)get(instance, "vk" #name))
    VkApplicationInfo app = {.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion=VK_API_VERSION_1_1};
    VkInstanceCreateInfo ci = {.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo=&app};
    assert(INSTANCE(CreateInstance)(&ci, NULL, &instance) == VK_SUCCESS);
    VkPhysicalDevice physical;
    uint32_t count = 1;
    assert(INSTANCE(EnumeratePhysicalDevices)(instance, &count, &physical) == VK_SUCCESS && count == 1);
    VkPhysicalDeviceProperties props;
    INSTANCE(GetPhysicalDeviceProperties)(physical, &props);
    assert(props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && strstr(props.deviceName, "SwiftShader"));
    VkPhysicalDeviceMemoryProperties memory;
    INSTANCE(GetPhysicalDeviceMemoryProperties)(physical, &memory);
    float priority = 1;
    VkDeviceQueueCreateInfo q = {.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount=1, .pQueuePriorities=&priority};
    VkPhysicalDeviceFeatures features = {.shaderStorageImageExtendedFormats = VK_TRUE};
    VkDeviceCreateInfo d = {.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount=1,
                             .pQueueCreateInfos=&q, .pEnabledFeatures=&features};
    CPUQueue queue = {0};
    RNFXVKDevice vk = {.owner=&queue, .lookup=INSTANCE(GetDeviceProcAddr), .submit=submit,
                       .memoryTypeCount=memory.memoryTypeCount};
    for (unsigned i=0; i<vk.memoryTypeCount; ++i) vk.properties[i] = memory.memoryTypes[i].propertyFlags;
    assert(INSTANCE(CreateDevice)(physical, &d, NULL, &vk.device) == VK_SUCCESS);
#define DEVICE(name) ((PFN_vk##name)vk.lookup(vk.device, "vk" #name))
    DEVICE(GetDeviceQueue)(vk.device, 0, 0, &queue.queue);
    queue.submit = DEVICE(QueueSubmit);
    @autoreleasepool { run(&vk); }
    DEVICE(DestroyDevice)(vk.device, NULL);
    INSTANCE(DestroyInstance)(instance, NULL);
    dlclose(lib);
    puts("M2V FX Vulkan pixel checks passed (SwiftShader CPU, simulated M2V transfers)");
}
