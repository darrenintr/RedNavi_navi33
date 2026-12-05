// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 RedNavi contributors
//
// RedNavi end-to-end driver efficiency benchmark suite (Direct Vulkan/RADV vs RedNaviMTL).
// Measures pure RX 7600 GPU hardware timestamp time (T_gpu_vk), Direct Vulkan wall time
// (T_wall_vk), and RedNaviMTL wall time (T_wall_mtl) across compute, bandwidth, multi-dispatch,
// 1080p graphics shading, high-draw-call blended rendering, and micro-submission latency.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include "rn_efficiency_bench_spv.h"

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC);
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median_of(const double *vals, int n) {
    double tmp[64];
    if (n <= 0) return 0.0;
    if (n > 64) n = 64;
    memcpy(tmp, vals, (size_t)n * sizeof(double));
    qsort(tmp, (size_t)n, sizeof(double), cmp_double);
    if (n & 1) return tmp[n / 2];
    return 0.5 * (tmp[n / 2 - 1] + tmp[n / 2]);
}

// ============================================================================
// Direct Vulkan (RADV) harness
// ============================================================================

#define VK_INST_FUNCS(X) \
    X(DestroyInstance) \
    X(EnumeratePhysicalDevices) \
    X(GetPhysicalDeviceProperties) \
    X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceQueueFamilyProperties) \
    X(CreateDevice) \
    X(GetDeviceProcAddr)

#define VK_DEV_FUNCS(X) \
    X(DestroyDevice) \
    X(GetDeviceQueue) \
    X(DeviceWaitIdle) \
    X(QueueSubmit) \
    X(QueueWaitIdle) \
    X(CreateCommandPool) \
    X(DestroyCommandPool) \
    X(AllocateCommandBuffers) \
    X(FreeCommandBuffers) \
    X(ResetCommandBuffer) \
    X(BeginCommandBuffer) \
    X(EndCommandBuffer) \
    X(CreateFence) \
    X(DestroyFence) \
    X(WaitForFences) \
    X(ResetFences) \
    X(CreateQueryPool) \
    X(DestroyQueryPool) \
    X(GetQueryPoolResults) \
    X(CreateBuffer) \
    X(DestroyBuffer) \
    X(GetBufferMemoryRequirements) \
    X(AllocateMemory) \
    X(FreeMemory) \
    X(BindBufferMemory) \
    X(MapMemory) \
    X(UnmapMemory) \
    X(CreateImage) \
    X(DestroyImage) \
    X(GetImageMemoryRequirements) \
    X(BindImageMemory) \
    X(CreateImageView) \
    X(DestroyImageView) \
    X(CreateSampler) \
    X(DestroySampler) \
    X(CreateShaderModule) \
    X(DestroyShaderModule) \
    X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) \
    X(CreateDescriptorPool) \
    X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) \
    X(UpdateDescriptorSets) \
    X(CreatePipelineLayout) \
    X(DestroyPipelineLayout) \
    X(CreateComputePipelines) \
    X(CreateGraphicsPipelines) \
    X(DestroyPipeline) \
    X(CreateRenderPass) \
    X(DestroyRenderPass) \
    X(CreateFramebuffer) \
    X(DestroyFramebuffer) \
    X(CmdResetQueryPool) \
    X(CmdWriteTimestamp) \
    X(CmdPipelineBarrier) \
    X(CmdCopyBuffer) \
    X(CmdCopyBufferToImage) \
    X(CmdCopyImageToBuffer) \
    X(CmdBindPipeline) \
    X(CmdBindDescriptorSets) \
    X(CmdPushConstants) \
    X(CmdDispatch) \
    X(CmdBeginRenderPass) \
    X(CmdEndRenderPass) \
    X(CmdSetViewport) \
    X(CmdSetScissor) \
    X(CmdBindVertexBuffers) \
    X(CmdDraw)

typedef struct VkCtx {
    void *lib;
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue queue;
    uint32_t qfam;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceMemoryProperties mp;
    double tsPeriodNs;
    uint64_t tsMask;
    uint32_t uboAlign;
    VkCommandPool pool;
#define X(n) PFN_vk##n n;
    VK_INST_FUNCS(X)
    VK_DEV_FUNCS(X)
#undef X
} VkCtx;

typedef struct VkBuf {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *mapped;
    VkDeviceSize size;
} VkBuf;

typedef struct VkImg {
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t w, h;
    VkFormat fmt;
} VkImg;

#define VK_CHECK(expr) do { \
    VkResult _r = (expr); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "VK_CHECK failed (%d) at %s:%d: %s\n", (int)_r, __FILE__, __LINE__, #expr); \
        exit(10); \
    } \
} while (0)

static uint32_t vk_find_mem(const VkCtx *v, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < v->mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (v->mp.memoryTypes[i].propertyFlags & req) == req)
            return i;
    }
    fprintf(stderr, "vk_find_mem failed: bits=0x%x req=0x%x\n", bits, req);
    exit(11);
}

static VkBuf vk_make_buf(const VkCtx *v, VkDeviceSize size, VkBufferUsageFlags usage,
                         VkMemoryPropertyFlags props, int mapIt) {
    VkBuf b = {0};
    b.size = size;
    VkBufferCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VK_CHECK(v->CreateBuffer(v->dev, &ci, NULL, &b.buf));
    VkMemoryRequirements mr;
    v->GetBufferMemoryRequirements(v->dev, b.buf, &mr);
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = vk_find_mem(v, mr.memoryTypeBits, props),
    };
    VK_CHECK(v->AllocateMemory(v->dev, &ai, NULL, &b.mem));
    VK_CHECK(v->BindBufferMemory(v->dev, b.buf, b.mem, 0));
    if (mapIt) VK_CHECK(v->MapMemory(v->dev, b.mem, 0, size, 0, &b.mapped));
    return b;
}

static void vk_free_buf(const VkCtx *v, VkBuf *b) {
    if (!b->buf) return;
    if (b->mapped) v->UnmapMemory(v->dev, b->mem);
    v->DestroyBuffer(v->dev, b->buf, NULL);
    v->FreeMemory(v->dev, b->mem, NULL);
    memset(b, 0, sizeof(*b));
}

static VkImg vk_make_img(const VkCtx *v, uint32_t w, uint32_t h, VkFormat fmt,
                         VkImageUsageFlags usage, VkImageAspectFlags aspect) {
    VkImg im = {0};
    im.w = w; im.h = h; im.fmt = fmt;
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = {w, h, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(v->CreateImage(v->dev, &ci, NULL, &im.img));
    VkMemoryRequirements mr;
    v->GetImageMemoryRequirements(v->dev, im.img, &mr);
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = vk_find_mem(v, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VK_CHECK(v->AllocateMemory(v->dev, &ai, NULL, &im.mem));
    VK_CHECK(v->BindImageMemory(v->dev, im.img, im.mem, 0));
    VkImageViewCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = im.img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt,
        .subresourceRange = {aspect, 0, 1, 0, 1},
    };
    VK_CHECK(v->CreateImageView(v->dev, &vi, NULL, &im.view));
    return im;
}

static void vk_free_img(const VkCtx *v, VkImg *im) {
    if (!im->img) return;
    v->DestroyImageView(v->dev, im->view, NULL);
    v->DestroyImage(v->dev, im->img, NULL);
    v->FreeMemory(v->dev, im->mem, NULL);
    memset(im, 0, sizeof(*im));
}

static VkShaderModule vk_make_shader(const VkCtx *v, const uint32_t *words, size_t nwords) {
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = nwords * sizeof(uint32_t),
        .pCode = words,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    VK_CHECK(v->CreateShaderModule(v->dev, &ci, NULL, &mod));
    return mod;
}

static VkCommandBuffer vk_oneshot_begin(const VkCtx *v) {
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VK_CHECK(v->AllocateCommandBuffers(v->dev, &ai, &cb));
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VK_CHECK(v->BeginCommandBuffer(cb, &bi));
    return cb;
}

static void vk_oneshot_end(const VkCtx *v, VkCommandBuffer cb) {
    VK_CHECK(v->EndCommandBuffer(cb));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f = VK_NULL_HANDLE;
    VK_CHECK(v->CreateFence(v->dev, &fci, NULL, &f));
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    VK_CHECK(v->QueueSubmit(v->queue, 1, &si, f));
    VK_CHECK(v->WaitForFences(v->dev, 1, &f, VK_TRUE, UINT64_MAX));
    v->DestroyFence(v->dev, f, NULL);
    v->FreeCommandBuffers(v->dev, v->pool, 1, &cb);
}

static void vk_upload_buf(const VkCtx *v, const VkBuf *dst, const void *src, VkDeviceSize size) {
    VkBuf stg = vk_make_buf(v, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
    memcpy(stg.mapped, src, size);
    VkCommandBuffer cb = vk_oneshot_begin(v);
    VkBufferCopy c = {0, 0, size};
    v->CmdCopyBuffer(cb, stg.buf, dst->buf, 1, &c);
    vk_oneshot_end(v, cb);
    vk_free_buf(v, &stg);
}

static void vk_download_buf(const VkCtx *v, const VkBuf *src, void *dst, VkDeviceSize size) {
    VkBuf stg = vk_make_buf(v, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
    VkCommandBuffer cb = vk_oneshot_begin(v);
    VkBufferCopy c = {0, 0, size};
    v->CmdCopyBuffer(cb, src->buf, stg.buf, 1, &c);
    vk_oneshot_end(v, cb);
    memcpy(dst, stg.mapped, size);
    vk_free_buf(v, &stg);
}

static void vk_upload_rgba8_img(const VkCtx *v, const VkImg *dst, const void *pixels) {
    VkDeviceSize sz = (VkDeviceSize)dst->w * dst->h * 4;
    VkBuf stg = vk_make_buf(v, sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
    memcpy(stg.mapped, pixels, sz);
    VkCommandBuffer cb = vk_oneshot_begin(v);
    VkImageMemoryBarrier b1 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = dst->img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    v->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b1);
    VkBufferImageCopy reg = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {dst->w, dst->h, 1},
    };
    v->CmdCopyBufferToImage(cb, stg.buf, dst->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    VkImageMemoryBarrier b2 = b1;
    b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b2.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    v->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b2);
    vk_oneshot_end(v, cb);
    vk_free_buf(v, &stg);
}

static void vk_download_rgba8_img(const VkCtx *v, const VkImg *src, void *pixels) {
    VkDeviceSize sz = (VkDeviceSize)src->w * src->h * 4;
    VkBuf stg = vk_make_buf(v, sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
    VkCommandBuffer cb = vk_oneshot_begin(v);
    VkImageMemoryBarrier b1 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = src->img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    v->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, NULL, 0, NULL, 1, &b1);
    VkBufferImageCopy reg = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {src->w, src->h, 1},
    };
    v->CmdCopyImageToBuffer(cb, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stg.buf, 1, &reg);
    vk_oneshot_end(v, cb);
    memcpy(pixels, stg.mapped, sz);
    vk_free_buf(v, &stg);
}

static void vk_init(VkCtx *v, const char *vkLibPath) {
    memset(v, 0, sizeof(*v));
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 0);
    if (access("/Users/Shared/rednavi-dcc", F_OK) != 0)
        setenv("RADV_DEBUG", "nodcc,nofastclears", 0);
    v->lib = dlopen(vkLibPath, RTLD_NOW | RTLD_LOCAL);
    if (!v->lib) {
        fprintf(stderr, "dlopen(%s) failed: %s\n", vkLibPath, dlerror());
        exit(12);
    }
    v->gipa = (PFN_vkGetInstanceProcAddr)dlsym(v->lib, "vk_icdGetInstanceProcAddr");
    typedef VkResult (*neg_fn)(uint32_t *);
    neg_fn neg = (neg_fn)dlsym(v->lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    if (!v->gipa) { fprintf(stderr, "missing vk_icdGetInstanceProcAddr\n"); exit(13); }
    uint32_t ver = 5;
    if (neg) neg(&ver);
    PFN_vkCreateInstance createInst = (PFN_vkCreateInstance)v->gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "rn_efficiency_bench",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VK_CHECK(createInst(&ici, NULL, &v->inst));
#define X(n) v->n = (PFN_vk##n)v->gipa(v->inst, "vk" #n);
    VK_INST_FUNCS(X)
#undef X
    uint32_t n = 1;
    VK_CHECK(v->EnumeratePhysicalDevices(v->inst, &n, &v->pd));
    v->GetPhysicalDeviceProperties(v->pd, &v->props);
    v->GetPhysicalDeviceMemoryProperties(v->pd, &v->mp);
    v->tsPeriodNs = (double)v->props.limits.timestampPeriod;
    v->uboAlign = (uint32_t)(v->props.limits.minUniformBufferOffsetAlignment ? v->props.limits.minUniformBufferOffsetAlignment : 256);
    if (v->uboAlign < 64) v->uboAlign = 64;

    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    v->GetPhysicalDeviceQueueFamilyProperties(v->pd, &nq, qf);
    v->qfam = 0;
    for (uint32_t i = 0; i < nq; i++) {
        if ((qf[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            v->qfam = i;
            break;
        }
    }
    uint32_t bits = qf[v->qfam].timestampValidBits;
    v->tsMask = (bits == 0 || bits >= 64) ? UINT64_MAX : ((1ull << bits) - 1ull);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = v->qfam,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VK_CHECK(v->CreateDevice(v->pd, &dci, NULL, &v->dev));
#define X(n) v->n = (PFN_vk##n)v->GetDeviceProcAddr(v->dev, "vk" #n);
    VK_DEV_FUNCS(X)
#undef X
    v->GetDeviceQueue(v->dev, v->qfam, 0, &v->queue);
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = v->qfam,
    };
    VK_CHECK(v->CreateCommandPool(v->dev, &pci, NULL, &v->pool));
}

static void vk_shutdown(VkCtx *v) {
    if (v->dev) {
        v->DeviceWaitIdle(v->dev);
        if (v->pool) v->DestroyCommandPool(v->dev, v->pool, NULL);
        v->DestroyDevice(v->dev, NULL);
    }
    if (v->inst) v->DestroyInstance(v->inst, NULL);
}

// ============================================================================
// Metal (RedNaviMTL) loader + MSL shaders
// ============================================================================

static NSString *const kBenchMSL = @""
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"\n"
"struct FmaPC { uint count; float a; float b; float pad; };\n"
"kernel void bench_fma(device const float *src [[buffer(0)]],\n"
"                      device float *dst [[buffer(1)]],\n"
"                      constant FmaPC &pc [[buffer(2)]],\n"
"                      uint gid [[thread_position_in_grid]]) {\n"
"    if (gid >= pc.count) return;\n"
"    float x0 = src[gid];\n"
"    float x1 = x0 + 0.125f;\n"
"    float x2 = x0 + 0.25f;\n"
"    float x3 = x0 + 0.375f;\n"
"    float a = pc.a, b = pc.b;\n"
"    for (int i = 0; i < 4; i++) {\n"
"        for (int j = 0; j < 16; j++) {\n"
"            x0 = fma(x0, a, b); x1 = fma(x1, a, b); x2 = fma(x2, a, b); x3 = fma(x3, a, b);\n"
"        }\n"
"    }\n"
"    dst[gid] = (x0 + x1) + (x2 + x3);\n"
"}\n"
"\n"
"struct SaxpyPC { uint count; float alpha; float pad0; float pad1; };\n"
"kernel void bench_saxpy(device const float4 *a [[buffer(0)]],\n"
"                        device const float4 *b [[buffer(1)]],\n"
"                        device float4 *c [[buffer(2)]],\n"
"                        constant SaxpyPC &pc [[buffer(3)]],\n"
"                        uint gid [[thread_position_in_grid]]) {\n"
"    if (gid >= pc.count) return;\n"
"    c[gid] = fma(a[gid], float4(pc.alpha), b[gid]);\n"
"}\n"
"\n"
"struct ChainParams { uint count; float scale; float bias; float pad; };\n"
"kernel void bench_chain(device const float4 *src [[buffer(0)]],\n"
"                        device float4 *dst [[buffer(1)]],\n"
"                        constant ChainParams &u [[buffer(2)]],\n"
"                        uint gid [[thread_position_in_grid]]) {\n"
"    if (gid >= u.count) return;\n"
"    float4 v = src[gid];\n"
"    v = fma(v, float4(u.scale), float4(u.bias));\n"
"    v = fma(v, float4(0.9995f), float4(0.0005f));\n"
"    dst[gid] = v;\n"
"}\n"
"\n"
"struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
"struct VParams { float4 rect; float4 color; };\n"
"struct VOut { float4 pos [[position]]; float2 uv; float4 color; };\n"
"vertex VOut bench_vert(VIn in [[stage_in]], constant VParams &u [[buffer(0)]]) {\n"
"    VOut o;\n"
"    float2 p = in.pos * u.rect.zw + u.rect.xy;\n"
"    o.pos = float4(p, 0.5f, 1.0f);\n"
"    o.uv = in.uv;\n"
"    o.color = u.color;\n"
"    return o;\n"
"}\n"
"\n"
"struct FParams { float4 tint; float iters; float pad0; float pad1; float pad2; };\n"
"fragment float4 bench_frag(VOut in [[stage_in]],\n"
"                           texture2d<float> tex0 [[texture(0)]],\n"
"                           sampler samp0 [[sampler(0)]],\n"
"                           constant FParams &u [[buffer(0)]]) {\n"
"    float4 t = tex0.sample(samp0, in.uv);\n"
"    float4 c = t * in.color * u.tint;\n"
"    float4 acc = c;\n"
"    int n = (int)u.iters;\n"
"    for (int i = 0; i < n; i++) {\n"
"        acc = fma(acc, float4(0.985f, 0.99f, 0.995f, 1.0f), float4(0.005f, 0.003f, 0.002f, 0.0f));\n"
"    }\n"
"    return float4(acc.rgb, in.color.a);\n"
"}\n";

typedef struct MtlCtx {
    id<MTLDevice> dev;
    id<MTLCommandQueue> q;
    id<MTLLibrary> lib;
    id<MTLComputePipelineState> psoFma;
    id<MTLComputePipelineState> psoSaxpy;
    id<MTLComputePipelineState> psoChain;
    id<MTLRenderPipelineState> psoGfxOpaque;
    id<MTLRenderPipelineState> psoGfxBlend;
    id<MTLDepthStencilState> dsLessEq;
    id<MTLSamplerState> samp;
} MtlCtx;

static id<MTLDevice> mtl_open_offscreen_bundle(const char *bundlePath) {
    NSBundle *b = [NSBundle bundleWithPath:@(bundlePath)];
    NSError *err = nil;
    if (![b loadAndReturnError:&err]) {
        fprintf(stderr, "Failed to load Metal bundle %s: %s\n",
                bundlePath, err.localizedDescription.UTF8String ?: "unknown");
        exit(20);
    }
    Class k = objc_getClass("RedNaviMTLDevice");
    io_service_t svc = 0;
    io_iterator_t it = 0;
    if (k && IORegistryCreateIterator(kIOMainPortDefault, kIOServicePlane, kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
        io_object_t o;
        while (!svc && (o = IOIteratorNext(it))) {
            if (IOObjectConformsTo(o, "IOAccelerator")) svc = o;
            else IOObjectRelease(o);
        }
        IOObjectRelease(it);
    }
    if (!k || !svc) {
        fprintf(stderr, "RedNaviMTLDevice class or IOAccelerator not found\n");
        exit(21);
    }
    id d = ((id (*)(id, SEL))objc_msgSend)((id)k, sel_registerName("alloc"));
    id<MTLDevice> dev = ((id (*)(id, SEL, unsigned))objc_msgSend)(d, sel_registerName("initWithAcceleratorPort:"), svc);
    if (!dev) { fprintf(stderr, "initWithAcceleratorPort failed\n"); exit(22); }
    return dev;
}

static void mtl_init(MtlCtx *m, const char *bundlePath) {
    *m = (MtlCtx){0};
    m->dev = mtl_open_offscreen_bundle(bundlePath);
    m->q = [m->dev newCommandQueue];
    NSError *err = nil;
    MTLCompileOptions *opts = [MTLCompileOptions new];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    opts.fastMathEnabled = NO;
#pragma clang diagnostic pop
    m->lib = [m->dev newLibraryWithSource:kBenchMSL options:opts error:&err];
    if (!m->lib) {
        fprintf(stderr, "MSL compile error: %s\n", err.localizedDescription.UTF8String ?: "unknown");
        exit(23);
    }
    m->psoFma = [m->dev newComputePipelineStateWithFunction:[m->lib newFunctionWithName:@"bench_fma"] error:&err];
    if (!m->psoFma) { fprintf(stderr, "psoFma: %s\n", err.localizedDescription.UTF8String); exit(24); }
    m->psoSaxpy = [m->dev newComputePipelineStateWithFunction:[m->lib newFunctionWithName:@"bench_saxpy"] error:&err];
    if (!m->psoSaxpy) { fprintf(stderr, "psoSaxpy: %s\n", err.localizedDescription.UTF8String); exit(24); }
    m->psoChain = [m->dev newComputePipelineStateWithFunction:[m->lib newFunctionWithName:@"bench_chain"] error:&err];
    if (!m->psoChain) { fprintf(stderr, "psoChain: %s\n", err.localizedDescription.UTF8String); exit(24); }

    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 1;
    vd.attributes[1].format = MTLVertexFormatFloat2;
    vd.attributes[1].offset = 8;
    vd.attributes[1].bufferIndex = 1;
    vd.layouts[1].stride = 16;
    vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;

    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [m->lib newFunctionWithName:@"bench_vert"];
    rpd.fragmentFunction = [m->lib newFunctionWithName:@"bench_frag"];
    rpd.vertexDescriptor = vd;
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    m->psoGfxOpaque = [m->dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!m->psoGfxOpaque) { fprintf(stderr, "psoGfxOpaque: %s\n", err.localizedDescription.UTF8String); exit(25); }

    rpd.depthAttachmentPixelFormat = MTLPixelFormatInvalid;
    rpd.colorAttachments[0].blendingEnabled = YES;
    rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
    rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
    m->psoGfxBlend = [m->dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    if (!m->psoGfxBlend) { fprintf(stderr, "psoGfxBlend: %s\n", err.localizedDescription.UTF8String); exit(25); }

    MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
    dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
    dsd.depthWriteEnabled = YES;
    m->dsLessEq = [m->dev newDepthStencilStateWithDescriptor:dsd];

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeRepeat;
    sd.tAddressMode = MTLSamplerAddressModeRepeat;
    m->samp = [m->dev newSamplerStateWithDescriptor:sd];
}

// Shared uniform structs
typedef struct { uint32_t count; float a; float b; float pad; } FmaPC;
typedef struct { uint32_t count; float alpha; float pad0; float pad1; } SaxpyPC;
typedef struct { uint32_t count; float scale; float bias; float pad; } ChainParams;
typedef struct { float rect[4]; float color[4]; } VParams;
typedef struct { float tint[4]; float iters; float pad0, pad1, pad2; } FParams;
typedef struct { float x, y, u, v; } Vertex2D;

static const Vertex2D kQuadVerts[6] = {
    {-1.0f, -1.0f, 0.0f, 0.0f},
    { 1.0f, -1.0f, 1.0f, 0.0f},
    { 1.0f,  1.0f, 1.0f, 1.0f},
    {-1.0f, -1.0f, 0.0f, 0.0f},
    { 1.0f,  1.0f, 1.0f, 1.0f},
    {-1.0f,  1.0f, 0.0f, 1.0f},
};

static int g_diag_gaps = 0;
static int g_sustained = 0;
static void analyze_cb_gaps(const char *tag, const uint64_t *ts, int ncbs, double periodNs, uint64_t mask,
                            double *steadyGapMsOut, double *preemptMsOut, int *preemptCountOut, int printDiag);

typedef struct RunMetrics {
    double wallMs;
    double cpuMs;       // caller submit-loop time before final wait (MTL diagnostics)
    double gpuExecMs;   // sum of per-CB GPU timestamps (VK only)
    double gpuSpanMs;   // last_end - first_start GPU timestamp (VK only)
    double steadyGapMs; // inter-CB GPU gaps excluding >250us external desktop preemptions
    double preemptMs;   // >250us external desktop preemption spikes on shared display ring
    int preemptCount;
    double checksum;
} RunMetrics;

// ============================================================================
// B1: Compute ALU Sustained (FP32 256-FMA, 4M elems, 8 disp/CB x 32 CBs = 256)
// ============================================================================

enum {
    B1_N = 4 * 1024 * 1024,
    B1_DISP_PER_CB = 8,
    B1_CBS = 32,
    B1_RING = 8,
};

typedef struct VkB1State {
    VkBuf src, dst, ubo;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkDescriptorSet ds;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkCommandBuffer cbs[B1_RING];
    VkFence fences[B1_RING];
    VkQueryPool qp;
} VkB1State;

static void vk_b1_init(const VkCtx *v, VkB1State *s) {
    memset(s, 0, sizeof(*s));
    VkDeviceSize sz = (VkDeviceSize)B1_N * sizeof(float);
    s->src = vk_make_buf(v, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    s->dst = vk_make_buf(v, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    s->ubo = vk_make_buf(v, 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
    FmaPC pc0 = {B1_N, 0.99f, 0.005f, 0.0f};
    memcpy(s->ubo.mapped, &pc0, sizeof(pc0));
    float *init = malloc(sz);
    for (uint32_t i = 0; i < B1_N; i++) init[i] = (float)(i & 1023) * 0.001f + 0.1f;
    vk_upload_buf(v, &s->src, init, sz);
    free(init);

    VkDescriptorSetLayoutBinding binds[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dlci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = binds};
    VK_CHECK(v->CreateDescriptorSetLayout(v->dev, &dlci, NULL, &s->dsl));

    VkDescriptorPoolSize ps[2] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
    };
    VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps};
    VK_CHECK(v->CreateDescriptorPool(v->dev, &dpci, NULL, &s->dpool));
    VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->dpool, .descriptorSetCount = 1, .pSetLayouts = &s->dsl};
    VK_CHECK(v->AllocateDescriptorSets(v->dev, &dsai, &s->ds));

    VkDescriptorBufferInfo bi[3] = {{s->src.buf, 0, sz}, {s->dst.buf, 0, sz}, {s->ubo.buf, 0, sizeof(FmaPC)}};
    VkWriteDescriptorSet w[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->ds, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->ds, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[2]},
    };
    v->UpdateDescriptorSets(v->dev, 3, w, 0, NULL);

    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &s->dsl};
    VK_CHECK(v->CreatePipelineLayout(v->dev, &plci, NULL, &s->pl));

    VkShaderModule sm = vk_make_shader(v, bench_fma_comp_spv, sizeof(bench_fma_comp_spv) / 4);
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
        .layout = s->pl,
    };
    VK_CHECK(v->CreateComputePipelines(v->dev, VK_NULL_HANDLE, 1, &cpci, NULL, &s->pipe));
    v->DestroyShaderModule(v->dev, sm, NULL);

    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = v->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = B1_RING};
    VK_CHECK(v->AllocateCommandBuffers(v->dev, &cbai, s->cbs));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (int i = 0; i < B1_RING; i++) VK_CHECK(v->CreateFence(v->dev, &fci, NULL, &s->fences[i]));

    VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = B1_CBS * 2};
    VK_CHECK(v->CreateQueryPool(v->dev, &qpci, NULL, &s->qp));
}

static RunMetrics vk_b1_run(const VkCtx *v, VkB1State *s, int verify) {
    RunMetrics m = {0};
    const int dispPerCb = g_sustained ? B1_DISP_PER_CB * 2 : B1_DISP_PER_CB;
    FmaPC pc = {B1_N, 0.99f, 0.005f, 0.0f};
    memcpy(s->ubo.mapped, &pc, sizeof(pc));
    uint32_t groups = (B1_N + 255) / 256;
    VkMemoryBarrier mbar = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    int used[B1_RING] = {0};
    uint64_t t0 = now_ns();
    for (int c = 0; c < B1_CBS; c++) {
        int slot = c % B1_RING;
        if (used[slot]) {
            VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[slot], VK_TRUE, UINT64_MAX));
            VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[slot]));
        }
        VkCommandBuffer cb = s->cbs[slot];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        v->CmdResetQueryPool(cb, s->qp, (uint32_t)(c * 2), 2);
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s->qp, (uint32_t)(c * 2));
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipe);
        v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pl, 0, 1, &s->ds, 0, NULL);
        for (int d = 0; d < dispPerCb; d++) {
            v->CmdDispatch(cb, groups, 1, 1);
            if (d + 1 < dispPerCb) {
                v->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                      0, 1, &mbar, 0, NULL, 0, NULL);
            }
        }
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->qp, (uint32_t)(c * 2 + 1));
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, s->fences[slot]));
        used[slot] = 1;
    }
    for (int i = 0; i < B1_RING; i++) {
        if (used[i]) {
            VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[i], VK_TRUE, UINT64_MAX));
            VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[i]));
        }
    }
    uint64_t t1 = now_ns();
    m.wallMs = (double)(t1 - t0) / 1e6;

    uint64_t ts[B1_CBS * 2];
    if (v->GetQueryPoolResults(v->dev, s->qp, 0, B1_CBS * 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double sumNs = 0.0;
        for (int c = 0; c < B1_CBS; c++) {
            uint64_t dt = (ts[c * 2 + 1] - ts[c * 2]) & v->tsMask;
            sumNs += (double)dt * v->tsPeriodNs;
        }
        m.gpuExecMs = sumNs / 1e6;
        uint64_t span = (ts[(B1_CBS - 1) * 2 + 1] - ts[0]) & v->tsMask;
        m.gpuSpanMs = (double)span * v->tsPeriodNs / 1e6;
        analyze_cb_gaps("B1", ts, B1_CBS, v->tsPeriodNs, v->tsMask,
                        &m.steadyGapMs, &m.preemptMs, &m.preemptCount, verify);
    }
    if (verify) {
        float sample[16];
        vk_download_buf(v, &s->dst, sample, sizeof(sample));
        double sum = 0;
        for (int i = 0; i < 16; i++) sum += sample[i];
        m.checksum = sum;
    }
    return m;
}

static void vk_b1_free(const VkCtx *v, VkB1State *s) {
    v->DestroyQueryPool(v->dev, s->qp, NULL);
    for (int i = 0; i < B1_RING; i++) v->DestroyFence(v->dev, s->fences[i], NULL);
    v->FreeCommandBuffers(v->dev, v->pool, B1_RING, s->cbs);
    v->DestroyPipeline(v->dev, s->pipe, NULL);
    v->DestroyPipelineLayout(v->dev, s->pl, NULL);
    v->DestroyDescriptorPool(v->dev, s->dpool, NULL);
    v->DestroyDescriptorSetLayout(v->dev, s->dsl, NULL);
    vk_free_buf(v, &s->src);
    vk_free_buf(v, &s->dst);
    vk_free_buf(v, &s->ubo);
}

typedef struct MtlB1State {
    id<MTLBuffer> src, dst;
} MtlB1State;

static void mtl_b1_init(const MtlCtx *mc, MtlB1State *s) {
    size_t sz = (size_t)B1_N * sizeof(float);
    id<MTLBuffer> stg = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
    float *p = (float *)stg.contents;
    for (uint32_t i = 0; i < B1_N; i++) p[i] = (float)(i & 1023) * 0.001f + 0.1f;
    s->src = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    s->dst = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = [mc->q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromBuffer:stg sourceOffset:0 toBuffer:s->src destinationOffset:0 size:sz];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}

static RunMetrics mtl_b1_run(const MtlCtx *mc, MtlB1State *s, int verify) {
    RunMetrics m = {0};
    const int dispPerCb = g_sustained ? B1_DISP_PER_CB * 2 : B1_DISP_PER_CB;
    FmaPC pc = {B1_N, 0.99f, 0.005f, 0.0f};
    MTLSize tg = MTLSizeMake(256, 1, 1);
    MTLSize grid = MTLSizeMake((B1_N + 255) / 256, 1, 1);
    id<MTLCommandBuffer> last = nil;
    uint64_t t0 = now_ns();
    for (int c = 0; c < B1_CBS; c++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mc->psoFma];
        [ce setBuffer:s->src offset:0 atIndex:0];
        [ce setBuffer:s->dst offset:0 atIndex:1];
        [ce setBytes:&pc length:sizeof(pc) atIndex:2];
        for (int d = 0; d < dispPerCb; d++) {
            [ce dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        }
        [ce endEncoding];
        [cb commit];
        last = cb;
    }
    uint64_t tSub = now_ns();
    [last waitUntilCompleted];
    uint64_t t1 = now_ns();
    m.cpuMs = (double)(tSub - t0) / 1e6;
    m.wallMs = (double)(t1 - t0) / 1e6;
    if (verify) {
        id<MTLBuffer> stg = [mc->dev newBufferWithLength:16 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:s->dst sourceOffset:0 toBuffer:stg destinationOffset:0 size:16 * sizeof(float)];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const float *p = (const float *)stg.contents;
        double sum = 0;
        for (int i = 0; i < 16; i++) sum += p[i];
        m.checksum = sum;
    }
    return m;
}

// ============================================================================
// B2: Compute VRAM Bandwidth (64 MiB x 3 SAXPY vec4, 4 disp/CB x 32 CBs)
// ============================================================================

enum {
    B2_VEC4S = 4 * 1024 * 1024, // 64 MiB per buffer
    B2_DISP_PER_CB = 4,
    B2_CBS = 32,
    B2_RING = 8,
};

typedef struct VkB2State {
    VkBuf a, b, c;
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkDescriptorSet ds;
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkCommandBuffer cbs[B2_RING];
    VkFence fences[B2_RING];
    VkQueryPool qp;
} VkB2State;

static void vk_b2_init(const VkCtx *v, VkB2State *s) {
    memset(s, 0, sizeof(*s));
    VkDeviceSize sz = (VkDeviceSize)B2_VEC4S * 16;
    s->a = vk_make_buf(v, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    s->b = vk_make_buf(v, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    s->c = vk_make_buf(v, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    float *tmp = malloc(sz);
    for (size_t i = 0; i < (size_t)B2_VEC4S * 4; i++) tmp[i] = (float)(i & 255) * 0.01f;
    vk_upload_buf(v, &s->a, tmp, sz);
    for (size_t i = 0; i < (size_t)B2_VEC4S * 4; i++) tmp[i] = 1.0f + (float)(i & 127) * 0.005f;
    vk_upload_buf(v, &s->b, tmp, sz);
    free(tmp);

    VkDescriptorSetLayoutBinding binds[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dlci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = binds};
    VK_CHECK(v->CreateDescriptorSetLayout(v->dev, &dlci, NULL, &s->dsl));
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3};
    VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
    VK_CHECK(v->CreateDescriptorPool(v->dev, &dpci, NULL, &s->dpool));
    VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->dpool, .descriptorSetCount = 1, .pSetLayouts = &s->dsl};
    VK_CHECK(v->AllocateDescriptorSets(v->dev, &dsai, &s->ds));
    VkDescriptorBufferInfo bi[3] = {{s->a.buf, 0, sz}, {s->b.buf, 0, sz}, {s->c.buf, 0, sz}};
    VkWriteDescriptorSet w[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->ds, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->ds, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2]},
    };
    v->UpdateDescriptorSets(v->dev, 3, w, 0, NULL);

    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SaxpyPC)};
    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &s->dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
    VK_CHECK(v->CreatePipelineLayout(v->dev, &plci, NULL, &s->pl));
    VkShaderModule sm = vk_make_shader(v, bench_saxpy_comp_spv, sizeof(bench_saxpy_comp_spv) / 4);
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
        .layout = s->pl,
    };
    VK_CHECK(v->CreateComputePipelines(v->dev, VK_NULL_HANDLE, 1, &cpci, NULL, &s->pipe));
    v->DestroyShaderModule(v->dev, sm, NULL);

    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = v->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = B2_RING};
    VK_CHECK(v->AllocateCommandBuffers(v->dev, &cbai, s->cbs));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (int i = 0; i < B2_RING; i++) VK_CHECK(v->CreateFence(v->dev, &fci, NULL, &s->fences[i]));
    VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = B2_CBS * 2};
    VK_CHECK(v->CreateQueryPool(v->dev, &qpci, NULL, &s->qp));
}

static RunMetrics vk_b2_run(const VkCtx *v, VkB2State *s, int verify) {
    RunMetrics m = {0};
    SaxpyPC pc = {B2_VEC4S, 2.5f, 0.0f, 0.0f};
    uint32_t groups = (B2_VEC4S + 255) / 256;
    VkMemoryBarrier mbar = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT};
    int used[B2_RING] = {0};
    uint64_t t0 = now_ns();
    for (int c = 0; c < B2_CBS; c++) {
        int slot = c % B2_RING;
        if (used[slot]) {
            VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[slot], VK_TRUE, UINT64_MAX));
            VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[slot]));
        }
        VkCommandBuffer cb = s->cbs[slot];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        v->CmdResetQueryPool(cb, s->qp, (uint32_t)(c * 2), 2);
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s->qp, (uint32_t)(c * 2));
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipe);
        v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pl, 0, 1, &s->ds, 0, NULL);
        v->CmdPushConstants(cb, s->pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        for (int d = 0; d < B2_DISP_PER_CB; d++) {
            v->CmdDispatch(cb, groups, 1, 1);
            if (d + 1 < B2_DISP_PER_CB) {
                v->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mbar, 0, NULL, 0, NULL);
            }
        }
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->qp, (uint32_t)(c * 2 + 1));
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, s->fences[slot]));
        used[slot] = 1;
    }
    for (int i = 0; i < B2_RING; i++) if (used[i]) {
        VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[i], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[i]));
    }
    uint64_t t1 = now_ns();
    m.wallMs = (double)(t1 - t0) / 1e6;
    uint64_t ts[B2_CBS * 2];
    if (v->GetQueryPoolResults(v->dev, s->qp, 0, B2_CBS * 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double sumNs = 0.0;
        for (int c = 0; c < B2_CBS; c++) sumNs += (double)((ts[c * 2 + 1] - ts[c * 2]) & v->tsMask) * v->tsPeriodNs;
        m.gpuExecMs = sumNs / 1e6;
        m.gpuSpanMs = (double)((ts[(B2_CBS - 1) * 2 + 1] - ts[0]) & v->tsMask) * v->tsPeriodNs / 1e6;
        analyze_cb_gaps("B2", ts, B2_CBS, v->tsPeriodNs, v->tsMask,
                        &m.steadyGapMs, &m.preemptMs, &m.preemptCount, verify);
    }
    if (verify) {
        float sample[16];
        vk_download_buf(v, &s->c, sample, sizeof(sample));
        double sum = 0; for (int i = 0; i < 16; i++) sum += sample[i];
        m.checksum = sum;
    }
    return m;
}

static void vk_b2_free(const VkCtx *v, VkB2State *s) {
    v->DestroyQueryPool(v->dev, s->qp, NULL);
    for (int i = 0; i < B2_RING; i++) v->DestroyFence(v->dev, s->fences[i], NULL);
    v->FreeCommandBuffers(v->dev, v->pool, B2_RING, s->cbs);
    v->DestroyPipeline(v->dev, s->pipe, NULL);
    v->DestroyPipelineLayout(v->dev, s->pl, NULL);
    v->DestroyDescriptorPool(v->dev, s->dpool, NULL);
    v->DestroyDescriptorSetLayout(v->dev, s->dsl, NULL);
    vk_free_buf(v, &s->a); vk_free_buf(v, &s->b); vk_free_buf(v, &s->c);
}

typedef struct MtlB2State { id<MTLBuffer> a, b, c; } MtlB2State;

static void mtl_b2_init(const MtlCtx *mc, MtlB2State *s) {
    size_t sz = (size_t)B2_VEC4S * 16;
    id<MTLBuffer> stgA = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
    id<MTLBuffer> stgB = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
    float *pa = (float *)stgA.contents, *pb = (float *)stgB.contents;
    for (size_t i = 0; i < (size_t)B2_VEC4S * 4; i++) {
        pa[i] = (float)(i & 255) * 0.01f;
        pb[i] = 1.0f + (float)(i & 127) * 0.005f;
    }
    s->a = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    s->b = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    s->c = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = [mc->q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromBuffer:stgA sourceOffset:0 toBuffer:s->a destinationOffset:0 size:sz];
    [bl copyFromBuffer:stgB sourceOffset:0 toBuffer:s->b destinationOffset:0 size:sz];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}

static RunMetrics mtl_b2_run(const MtlCtx *mc, MtlB2State *s, int verify) {
    RunMetrics m = {0};
    SaxpyPC pc = {B2_VEC4S, 2.5f, 0.0f, 0.0f};
    MTLSize tg = MTLSizeMake(256, 1, 1);
    MTLSize grid = MTLSizeMake((B2_VEC4S + 255) / 256, 1, 1);
    id<MTLCommandBuffer> last = nil;
    uint64_t t0 = now_ns();
    for (int c = 0; c < B2_CBS; c++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mc->psoSaxpy];
        [ce setBuffer:s->a offset:0 atIndex:0];
        [ce setBuffer:s->b offset:0 atIndex:1];
        [ce setBuffer:s->c offset:0 atIndex:2];
        [ce setBytes:&pc length:sizeof(pc) atIndex:3];
        for (int d = 0; d < B2_DISP_PER_CB; d++) [ce dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        [ce endEncoding];
        [cb commit];
        last = cb;
    }
    uint64_t tSub = now_ns();
    [last waitUntilCompleted];
    uint64_t t1 = now_ns();
    m.cpuMs = (double)(tSub - t0) / 1e6;
    m.wallMs = (double)(t1 - t0) / 1e6;
    if (verify) {
        id<MTLBuffer> stg = [mc->dev newBufferWithLength:16 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:s->c sourceOffset:0 toBuffer:stg destinationOffset:0 size:16 * sizeof(float)];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const float *p = (const float *)stg.contents;
        double sum = 0; for (int i = 0; i < 16; i++) sum += p[i];
        m.checksum = sum;
    }
    return m;
}

// ============================================================================
// B3: Multi-Dispatch Dependent Compute Chain (32 disp/CB x 24 CBs = 768)
// ============================================================================

enum {
    B3_VEC4S = 512 * 1024, // 8 MiB per buffer
    B3_DISP_PER_CB = 32,
    B3_CBS = 24,
    B3_RING = 8,
};

typedef struct VkB3State {
    VkBuf bufA, bufB, initBuf;
    VkBuf ubo[B3_RING];
    VkDescriptorSetLayout dsl;
    VkDescriptorPool dpool;
    VkDescriptorSet dsAB[B3_RING], dsBA[B3_RING];
    VkPipelineLayout pl;
    VkPipeline pipe;
    VkCommandBuffer cbs[B3_RING];
    VkFence fences[B3_RING];
    VkQueryPool qp;
} VkB3State;

static void vk_b3_init(const VkCtx *v, VkB3State *s) {
    memset(s, 0, sizeof(*s));
    VkDeviceSize sz = (VkDeviceSize)B3_VEC4S * 16;
    s->bufA = vk_make_buf(v, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    s->bufB = vk_make_buf(v, sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    s->initBuf = vk_make_buf(v, sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    float *tmp = malloc(sz);
    for (size_t i = 0; i < (size_t)B3_VEC4S * 4; i++) tmp[i] = 0.25f + (float)(i & 127) * 0.002f;
    vk_upload_buf(v, &s->initBuf, tmp, sz);
    free(tmp);

    VkDescriptorSetLayoutBinding binds[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo dlci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = binds};
    VK_CHECK(v->CreateDescriptorSetLayout(v->dev, &dlci, NULL, &s->dsl));
    VkDescriptorPoolSize ps[2] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, B3_RING * 4},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, B3_RING * 2},
    };
    VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = B3_RING * 2, .poolSizeCount = 2, .pPoolSizes = ps};
    VK_CHECK(v->CreateDescriptorPool(v->dev, &dpci, NULL, &s->dpool));

    const uint32_t b3MaxDisp = g_sustained ? (uint32_t)(B3_DISP_PER_CB * 4) : (uint32_t)B3_DISP_PER_CB;
    for (int i = 0; i < B3_RING; i++) {
        s->ubo[i] = vk_make_buf(v, (VkDeviceSize)v->uboAlign * b3MaxDisp, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
        VkDescriptorSetLayout lays[2] = {s->dsl, s->dsl};
        VkDescriptorSet sets[2];
        VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->dpool, .descriptorSetCount = 2, .pSetLayouts = lays};
        VK_CHECK(v->AllocateDescriptorSets(v->dev, &dsai, sets));
        s->dsAB[i] = sets[0]; s->dsBA[i] = sets[1];
        VkDescriptorBufferInfo biA = {s->bufA.buf, 0, sz}, biB = {s->bufB.buf, 0, sz}, biU = {s->ubo[i].buf, 0, sizeof(ChainParams)};
        VkWriteDescriptorSet w[6] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsAB[i], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &biA},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsAB[i], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &biB},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsAB[i], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &biU},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsBA[i], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &biB},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsBA[i], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &biA},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsBA[i], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &biU},
        };
        v->UpdateDescriptorSets(v->dev, 6, w, 0, NULL);
    }

    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &s->dsl};
    VK_CHECK(v->CreatePipelineLayout(v->dev, &plci, NULL, &s->pl));
    VkShaderModule sm = vk_make_shader(v, bench_chain_comp_spv, sizeof(bench_chain_comp_spv) / 4);
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main"},
        .layout = s->pl,
    };
    VK_CHECK(v->CreateComputePipelines(v->dev, VK_NULL_HANDLE, 1, &cpci, NULL, &s->pipe));
    v->DestroyShaderModule(v->dev, sm, NULL);

    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = v->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = B3_RING};
    VK_CHECK(v->AllocateCommandBuffers(v->dev, &cbai, s->cbs));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (int i = 0; i < B3_RING; i++) VK_CHECK(v->CreateFence(v->dev, &fci, NULL, &s->fences[i]));
    VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = B3_CBS * 2};
    VK_CHECK(v->CreateQueryPool(v->dev, &qpci, NULL, &s->qp));
}

static RunMetrics vk_b3_run(const VkCtx *v, VkB3State *s, int verify) {
    // Reset bufA from initBuf before timing
    VkCommandBuffer initCb = vk_oneshot_begin(v);
    VkBufferCopy cp = {0, 0, (VkDeviceSize)B3_VEC4S * 16};
    v->CmdCopyBuffer(initCb, s->initBuf.buf, s->bufA.buf, 1, &cp);
    vk_oneshot_end(v, initCb);

    RunMetrics m = {0};
    const int dispPerCb = g_sustained ? B3_DISP_PER_CB * 4 : B3_DISP_PER_CB;
    uint32_t groups = (B3_VEC4S + 255) / 256;
    VkMemoryBarrier mbar = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
    };
    int used[B3_RING] = {0};
    uint64_t t0 = now_ns();
    for (int c = 0; c < B3_CBS; c++) {
        int slot = c % B3_RING;
        if (used[slot]) {
            VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[slot], VK_TRUE, UINT64_MAX));
            VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[slot]));
        }
        uint8_t *ubase = (uint8_t *)s->ubo[slot].mapped;
        VkCommandBuffer cb = s->cbs[slot];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        v->CmdResetQueryPool(cb, s->qp, (uint32_t)(c * 2), 2);
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s->qp, (uint32_t)(c * 2));
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipe);
        for (int d = 0; d < dispPerCb; d++) {
            ChainParams u = {B3_VEC4S, 0.995f, 0.002f + (float)(d & 31) * 0.0001f, 0.0f};
            uint32_t dynOff = (uint32_t)d * v->uboAlign;
            memcpy(ubase + dynOff, &u, sizeof(u));
            VkDescriptorSet ds = (d & 1) ? s->dsBA[slot] : s->dsAB[slot];
            v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pl, 0, 1, &ds, 1, &dynOff);
            v->CmdDispatch(cb, groups, 1, 1);
            v->CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                  0, 1, &mbar, 0, NULL, 0, NULL);
        }
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->qp, (uint32_t)(c * 2 + 1));
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, s->fences[slot]));
        used[slot] = 1;
    }
    for (int i = 0; i < B3_RING; i++) if (used[i]) {
        VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[i], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[i]));
    }
    uint64_t t1 = now_ns();
    m.wallMs = (double)(t1 - t0) / 1e6;
    uint64_t ts[B3_CBS * 2];
    if (v->GetQueryPoolResults(v->dev, s->qp, 0, B3_CBS * 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double sumNs = 0.0;
        for (int c = 0; c < B3_CBS; c++) sumNs += (double)((ts[c * 2 + 1] - ts[c * 2]) & v->tsMask) * v->tsPeriodNs;
        m.gpuExecMs = sumNs / 1e6;
        m.gpuSpanMs = (double)((ts[(B3_CBS - 1) * 2 + 1] - ts[0]) & v->tsMask) * v->tsPeriodNs / 1e6;
        analyze_cb_gaps("B3", ts, B3_CBS, v->tsPeriodNs, v->tsMask,
                        &m.steadyGapMs, &m.preemptMs, &m.preemptCount, verify);
    }
    if (verify) {
        float sample[16];
        vk_download_buf(v, &s->bufA, sample, sizeof(sample));
        double sum = 0; for (int i = 0; i < 16; i++) sum += sample[i];
        m.checksum = sum;
    }
    return m;
}

static void vk_b3_free(const VkCtx *v, VkB3State *s) {
    v->DestroyQueryPool(v->dev, s->qp, NULL);
    for (int i = 0; i < B3_RING; i++) {
        v->DestroyFence(v->dev, s->fences[i], NULL);
        vk_free_buf(v, &s->ubo[i]);
    }
    v->FreeCommandBuffers(v->dev, v->pool, B3_RING, s->cbs);
    v->DestroyPipeline(v->dev, s->pipe, NULL);
    v->DestroyPipelineLayout(v->dev, s->pl, NULL);
    v->DestroyDescriptorPool(v->dev, s->dpool, NULL);
    v->DestroyDescriptorSetLayout(v->dev, s->dsl, NULL);
    vk_free_buf(v, &s->bufA); vk_free_buf(v, &s->bufB); vk_free_buf(v, &s->initBuf);
}

typedef struct MtlB3State { id<MTLBuffer> bufA, bufB, initBuf; } MtlB3State;

static void mtl_b3_init(const MtlCtx *mc, MtlB3State *s) {
    size_t sz = (size_t)B3_VEC4S * 16;
    id<MTLBuffer> stg = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
    float *p = (float *)stg.contents;
    for (size_t i = 0; i < (size_t)B3_VEC4S * 4; i++) p[i] = 0.25f + (float)(i & 127) * 0.002f;
    s->bufA = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    s->bufB = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    s->initBuf = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = [mc->q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromBuffer:stg sourceOffset:0 toBuffer:s->initBuf destinationOffset:0 size:sz];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}

static RunMetrics mtl_b3_run(const MtlCtx *mc, MtlB3State *s, int verify) {
    size_t sz = (size_t)B3_VEC4S * 16;
    {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:s->initBuf sourceOffset:0 toBuffer:s->bufA destinationOffset:0 size:sz];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }
    RunMetrics m = {0};
    const int dispPerCb = g_sustained ? B3_DISP_PER_CB * 4 : B3_DISP_PER_CB;
    MTLSize tg = MTLSizeMake(256, 1, 1);
    MTLSize grid = MTLSizeMake((B3_VEC4S + 255) / 256, 1, 1);
    id<MTLCommandBuffer> last = nil;
    uint64_t t0 = now_ns();
    for (int c = 0; c < B3_CBS; c++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mc->psoChain];
        for (int d = 0; d < dispPerCb; d++) {
            ChainParams u = {B3_VEC4S, 0.995f, 0.002f + (float)(d & 31) * 0.0001f, 0.0f};
            id<MTLBuffer> inB = (d & 1) ? s->bufB : s->bufA;
            id<MTLBuffer> outB = (d & 1) ? s->bufA : s->bufB;
            [ce setBuffer:inB offset:0 atIndex:0];
            [ce setBuffer:outB offset:0 atIndex:1];
            [ce setBytes:&u length:sizeof(u) atIndex:2];
            [ce dispatchThreadgroups:grid threadsPerThreadgroup:tg];
        }
        [ce endEncoding];
        [cb commit];
        last = cb;
    }
    uint64_t tSub = now_ns();
    [last waitUntilCompleted];
    uint64_t t1 = now_ns();
    m.cpuMs = (double)(tSub - t0) / 1e6;
    m.wallMs = (double)(t1 - t0) / 1e6;
    if (verify) {
        id<MTLBuffer> stg = [mc->dev newBufferWithLength:16 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:s->bufA sourceOffset:0 toBuffer:stg destinationOffset:0 size:16 * sizeof(float)];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const float *p = (const float *)stg.contents;
        double sum = 0; for (int i = 0; i < 16; i++) sum += p[i];
        m.checksum = sum;
    }
    return m;
}

// ============================================================================
// B4 & B5: Graphics 1080p Shading (B4) & High-Draw-Call Alpha Blending (B5)
// ============================================================================

enum {
    GFX_W = 1920,
    GFX_H = 1080,
    GFX_TEX = 512,
    B4_QUADS = 16,
    B4_FRAMES = 32,
    B5_QUADS = 256,
    B5_FRAMES = 32,
    GFX_RING = 8,
};

typedef struct VkGfxState {
    VkImg colorImg, depthImg, texImg, tinyColorImg;
    VkSampler samp;
    VkBuf vb;
    VkBuf vUbo[GFX_RING], fUbo[GFX_RING];
    VkDescriptorSetLayout dslV, dslF;
    VkDescriptorPool dpool;
    VkDescriptorSet dsV[GFX_RING], dsF[GFX_RING];
    VkPipelineLayout pl;
    VkRenderPass rpOpaque, rpBlend;
    VkFramebuffer fbOpaque, fbBlend, fbTiny;
    VkPipeline pipeOpaque, pipeBlend;
    VkCommandBuffer cbs[GFX_RING];
    VkFence fences[GFX_RING];
    VkQueryPool qp;
} VkGfxState;

static void fill_pattern_tex(uint8_t *px, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *p = px + (y * w + x) * 4;
            p[0] = (uint8_t)((x * 255) / (w - 1));
            p[1] = (uint8_t)((y * 255) / (h - 1));
            p[2] = (uint8_t)(((x ^ y) & 0xff));
            p[3] = 255;
        }
    }
}

static void vk_gfx_init(const VkCtx *v, VkGfxState *s) {
    memset(s, 0, sizeof(*s));
    s->colorImg = vk_make_img(v, GFX_W, GFX_H, VK_FORMAT_R8G8B8A8_UNORM,
                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    s->tinyColorImg = vk_make_img(v, 64, 64, VK_FORMAT_R8G8B8A8_UNORM,
                                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    s->depthImg = vk_make_img(v, GFX_W, GFX_H, VK_FORMAT_D32_SFLOAT,
                              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    s->texImg = vk_make_img(v, GFX_TEX, GFX_TEX, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    uint8_t *px = malloc((size_t)GFX_TEX * GFX_TEX * 4);
    fill_pattern_tex(px, GFX_TEX, GFX_TEX);
    vk_upload_rgba8_img(v, &s->texImg, px);
    free(px);

    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR,
        .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT,
    };
    VK_CHECK(v->CreateSampler(v->dev, &sci, NULL, &s->samp));

    s->vb = vk_make_buf(v, sizeof(kQuadVerts), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0);
    vk_upload_buf(v, &s->vb, kQuadVerts, sizeof(kQuadVerts));

    VkDescriptorSetLayoutBinding vBind = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo vdci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &vBind};
    VK_CHECK(v->CreateDescriptorSetLayout(v->dev, &vdci, NULL, &s->dslV));

    VkDescriptorSetLayoutBinding fBinds[3] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL},
    };
    VkDescriptorSetLayoutCreateInfo fdci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = fBinds};
    VK_CHECK(v->CreateDescriptorSetLayout(v->dev, &fdci, NULL, &s->dslF));

    VkDescriptorPoolSize ps[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, GFX_RING * 2},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, GFX_RING},
        {VK_DESCRIPTOR_TYPE_SAMPLER, GFX_RING},
    };
    VkDescriptorPoolCreateInfo dpci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = GFX_RING * 2, .poolSizeCount = 3, .pPoolSizes = ps};
    VK_CHECK(v->CreateDescriptorPool(v->dev, &dpci, NULL, &s->dpool));

    uint32_t maxDraws = g_sustained ? (uint32_t)(B5_QUADS * 4) : (uint32_t)B5_QUADS;
    for (int i = 0; i < GFX_RING; i++) {
        s->vUbo[i] = vk_make_buf(v, (VkDeviceSize)v->uboAlign * maxDraws, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
        s->fUbo[i] = vk_make_buf(v, (VkDeviceSize)v->uboAlign * maxDraws, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1);
        VkDescriptorSetAllocateInfo vai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->dpool, .descriptorSetCount = 1, .pSetLayouts = &s->dslV};
        VK_CHECK(v->AllocateDescriptorSets(v->dev, &vai, &s->dsV[i]));
        VkDescriptorSetAllocateInfo fai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s->dpool, .descriptorSetCount = 1, .pSetLayouts = &s->dslF};
        VK_CHECK(v->AllocateDescriptorSets(v->dev, &fai, &s->dsF[i]));
        VkDescriptorBufferInfo bv = {s->vUbo[i].buf, 0, sizeof(VParams)};
        VkDescriptorBufferInfo bf = {s->fUbo[i].buf, 0, sizeof(FParams)};
        VkDescriptorImageInfo ii = {.imageView = s->texImg.view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo si = {.sampler = s->samp};
        VkWriteDescriptorSet w[4] = {
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsV[i], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bv},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsF[i], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsF[i], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &si},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s->dsF[i], .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bf},
        };
        v->UpdateDescriptorSets(v->dev, 4, w, 0, NULL);
    }

    VkDescriptorSetLayout dsls[2] = {s->dslV, s->dslF};
    VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = dsls};
    VK_CHECK(v->CreatePipelineLayout(v->dev, &plci, NULL, &s->pl));

    // Opaque render pass (color + depth)
    VkAttachmentDescription attsO[2] = {
        {.format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
        {.format = VK_FORMAT_D32_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL},
    };
    VkAttachmentReference cRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference dRef = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription spO = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cRef, .pDepthStencilAttachment = &dRef};
    VkRenderPassCreateInfo rpOci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2, .pAttachments = attsO, .subpassCount = 1, .pSubpasses = &spO};
    VK_CHECK(v->CreateRenderPass(v->dev, &rpOci, NULL, &s->rpOpaque));

    // Blend render pass (color only)
    VkSubpassDescription spB = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cRef};
    VkRenderPassCreateInfo rpBci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attsO[0], .subpassCount = 1, .pSubpasses = &spB};
    VK_CHECK(v->CreateRenderPass(v->dev, &rpBci, NULL, &s->rpBlend));

    VkImageView viewsO[2] = {s->colorImg.view, s->depthImg.view};
    VkFramebufferCreateInfo fbOci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->rpOpaque, .attachmentCount = 2, .pAttachments = viewsO, .width = GFX_W, .height = GFX_H, .layers = 1};
    VK_CHECK(v->CreateFramebuffer(v->dev, &fbOci, NULL, &s->fbOpaque));
    VkFramebufferCreateInfo fbBci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->rpBlend, .attachmentCount = 1, .pAttachments = &viewsO[0], .width = GFX_W, .height = GFX_H, .layers = 1};
    VK_CHECK(v->CreateFramebuffer(v->dev, &fbBci, NULL, &s->fbBlend));
    VkFramebufferCreateInfo fbTci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = s->rpBlend, .attachmentCount = 1, .pAttachments = &s->tinyColorImg.view, .width = 64, .height = 64, .layers = 1};
    VK_CHECK(v->CreateFramebuffer(v->dev, &fbTci, NULL, &s->fbTiny));

    VkShaderModule vs = vk_make_shader(v, bench_gfx_vert_spv, sizeof(bench_gfx_vert_spv) / 4);
    VkShaderModule fs = vk_make_shader(v, bench_gfx_frag_spv, sizeof(bench_gfx_frag_spv) / 4);
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"},
    };
    VkVertexInputBindingDescription vbd = {0, sizeof(Vertex2D), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription vad[2] = {
        {0, 0, VK_FORMAT_R32G32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, 8},
    };
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vbd, .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = vad};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo dsO = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE, .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL};
    VkPipelineDepthStencilStateCreateInfo dsB = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cbAttO = {.blendEnable = VK_FALSE, .colorWriteMask = 0xf};
    VkPipelineColorBlendAttachmentState cbAttB = {
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
        .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
        .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = 0xf,
    };
    VkPipelineColorBlendStateCreateInfo cbO = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cbAttO};
    VkPipelineColorBlendStateCreateInfo cbB = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cbAttB};
    VkDynamicState dyns[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyns};

    VkGraphicsPipelineCreateInfo gpO = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &dsO,
        .pColorBlendState = &cbO, .pDynamicState = &dyn,
        .layout = s->pl, .renderPass = s->rpOpaque, .subpass = 0,
    };
    VK_CHECK(v->CreateGraphicsPipelines(v->dev, VK_NULL_HANDLE, 1, &gpO, NULL, &s->pipeOpaque));
    VkGraphicsPipelineCreateInfo gpB = gpO;
    gpB.pDepthStencilState = &dsB;
    gpB.pColorBlendState = &cbB;
    gpB.renderPass = s->rpBlend;
    VK_CHECK(v->CreateGraphicsPipelines(v->dev, VK_NULL_HANDLE, 1, &gpB, NULL, &s->pipeBlend));
    v->DestroyShaderModule(v->dev, vs, NULL);
    v->DestroyShaderModule(v->dev, fs, NULL);

    VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = v->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = GFX_RING};
    VK_CHECK(v->AllocateCommandBuffers(v->dev, &cbai, s->cbs));
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (int i = 0; i < GFX_RING; i++) VK_CHECK(v->CreateFence(v->dev, &fci, NULL, &s->fences[i]));
    VkQueryPoolCreateInfo qpci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = B5_FRAMES * 2};
    VK_CHECK(v->CreateQueryPool(v->dev, &qpci, NULL, &s->qp));
}

static RunMetrics vk_gfx_run(const VkCtx *v, VkGfxState *s, int blendMode, int verify) {
    RunMetrics m = {0};
    int frames = blendMode ? B5_FRAMES : B4_FRAMES;
    int quads = blendMode ? (g_sustained ? B5_QUADS * 4 : B5_QUADS) : (g_sustained ? B4_QUADS * 4 : B4_QUADS);
    float iters = blendMode ? 2.0f : 16.0f;
    int used[GFX_RING] = {0};
    VkClearValue clears[2] = {
        {.color = {.float32 = {0.05f, 0.08f, 0.12f, 1.0f}}},
        {.depthStencil = {1.0f, 0}},
    };
    // Flip viewport Y in Vulkan to match Metal NDC (+Y up)
    VkViewport vp = {0.0f, (float)GFX_H, (float)GFX_W, -(float)GFX_H, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {GFX_W, GFX_H}};
    VkDeviceSize vbOff = 0;

    uint64_t t0 = now_ns();
    for (int f = 0; f < frames; f++) {
        int slot = f % GFX_RING;
        if (used[slot]) {
            VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[slot], VK_TRUE, UINT64_MAX));
            VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[slot]));
        }
        uint8_t *vbase = (uint8_t *)s->vUbo[slot].mapped;
        uint8_t *fbase = (uint8_t *)s->fUbo[slot].mapped;
        VkCommandBuffer cb = s->cbs[slot];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        v->CmdResetQueryPool(cb, s->qp, (uint32_t)(f * 2), 2);
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s->qp, (uint32_t)(f * 2));
        VkRenderPassBeginInfo rpbi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = blendMode ? s->rpBlend : s->rpOpaque,
            .framebuffer = blendMode ? s->fbBlend : s->fbOpaque,
            .renderArea = sc,
            .clearValueCount = blendMode ? 1u : 2u,
            .pClearValues = clears,
        };
        v->CmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        v->CmdSetViewport(cb, 0, 1, &vp);
        v->CmdSetScissor(cb, 0, 1, &sc);
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, blendMode ? s->pipeBlend : s->pipeOpaque);
        v->CmdBindVertexBuffers(cb, 0, 1, &s->vb.buf, &vbOff);
        for (int q = 0; q < quads; q++) {
            VParams vup;
            FParams fup = {{0.95f, 0.90f, 0.85f, 1.0f}, iters, 0, 0, 0};
            if (!blendMode) {
                int qm = q & 15;
                vup.rect[0] = 0.0f; vup.rect[1] = 0.0f; vup.rect[2] = 1.0f; vup.rect[3] = 1.0f;
                vup.color[0] = 0.4f + 0.03f * (float)qm;
                vup.color[1] = 0.5f + 0.02f * (float)qm;
                vup.color[2] = 0.6f + 0.01f * (float)qm;
                vup.color[3] = 1.0f;
            } else {
                int gx = q & 15, gy = (q >> 4) & 15;
                vup.rect[0] = -0.85f + (float)gx * 0.113f;
                vup.rect[1] = -0.85f + (float)gy * 0.113f;
                vup.rect[2] = 0.14f;
                vup.rect[3] = 0.14f;
                vup.color[0] = 0.25f + 0.04f * (float)gx;
                vup.color[1] = 0.25f + 0.04f * (float)gy;
                vup.color[2] = 0.7f - 0.02f * (float)((gx + gy) & 15);
                vup.color[3] = 0.35f;
            }
            uint32_t dynOff = (uint32_t)q * v->uboAlign;
            memcpy(vbase + dynOff, &vup, sizeof(vup));
            memcpy(fbase + dynOff, &fup, sizeof(fup));
            VkDescriptorSet sets[2] = {s->dsV[slot], s->dsF[slot]};
            uint32_t offs[2] = {dynOff, dynOff};
            v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->pl, 0, 2, sets, 2, offs);
            v->CmdDraw(cb, 6, 1, 0, 0);
        }
        v->CmdEndRenderPass(cb);
        v->CmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s->qp, (uint32_t)(f * 2 + 1));
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, s->fences[slot]));
        used[slot] = 1;
    }
    for (int i = 0; i < GFX_RING; i++) if (used[i]) {
        VK_CHECK(v->WaitForFences(v->dev, 1, &s->fences[i], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &s->fences[i]));
    }
    uint64_t t1 = now_ns();
    m.wallMs = (double)(t1 - t0) / 1e6;
    uint64_t ts[B5_FRAMES * 2];
    if (v->GetQueryPoolResults(v->dev, s->qp, 0, (uint32_t)(frames * 2), (size_t)frames * 2 * sizeof(uint64_t), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double sumNs = 0.0;
        for (int f = 0; f < frames; f++) sumNs += (double)((ts[f * 2 + 1] - ts[f * 2]) & v->tsMask) * v->tsPeriodNs;
        m.gpuExecMs = sumNs / 1e6;
        m.gpuSpanMs = (double)((ts[(frames - 1) * 2 + 1] - ts[0]) & v->tsMask) * v->tsPeriodNs / 1e6;
        analyze_cb_gaps(blendMode ? "B5" : "B4", ts, frames, v->tsPeriodNs, v->tsMask,
                        &m.steadyGapMs, &m.preemptMs, &m.preemptCount, verify);
    }
    if (verify) {
        uint8_t *px = malloc((size_t)GFX_W * GFX_H * 4);
        vk_download_rgba8_img(v, &s->colorImg, px);
        double sum = 0;
        for (size_t i = 0; i < (size_t)GFX_W * GFX_H * 4; i += 997) sum += px[i];
        m.checksum = sum;
        free(px);
    }
    return m;
}

static void vk_gfx_free(const VkCtx *v, VkGfxState *s) {
    v->DestroyQueryPool(v->dev, s->qp, NULL);
    for (int i = 0; i < GFX_RING; i++) {
        v->DestroyFence(v->dev, s->fences[i], NULL);
        vk_free_buf(v, &s->vUbo[i]);
        vk_free_buf(v, &s->fUbo[i]);
    }
    v->FreeCommandBuffers(v->dev, v->pool, GFX_RING, s->cbs);
    v->DestroyPipeline(v->dev, s->pipeOpaque, NULL);
    v->DestroyPipeline(v->dev, s->pipeBlend, NULL);
    v->DestroyFramebuffer(v->dev, s->fbOpaque, NULL);
    v->DestroyFramebuffer(v->dev, s->fbBlend, NULL);
    v->DestroyFramebuffer(v->dev, s->fbTiny, NULL);
    v->DestroyRenderPass(v->dev, s->rpOpaque, NULL);
    v->DestroyRenderPass(v->dev, s->rpBlend, NULL);
    v->DestroyPipelineLayout(v->dev, s->pl, NULL);
    v->DestroyDescriptorPool(v->dev, s->dpool, NULL);
    v->DestroyDescriptorSetLayout(v->dev, s->dslV, NULL);
    v->DestroyDescriptorSetLayout(v->dev, s->dslF, NULL);
    vk_free_buf(v, &s->vb);
    v->DestroySampler(v->dev, s->samp, NULL);
    vk_free_img(v, &s->colorImg);
    vk_free_img(v, &s->tinyColorImg);
    vk_free_img(v, &s->depthImg);
    vk_free_img(v, &s->texImg);
}

typedef struct MtlGfxState {
    id<MTLTexture> colorTex, depthTex, sampleTex, tinyColorTex;
    id<MTLBuffer> vb;
} MtlGfxState;

static void mtl_gfx_init(const MtlCtx *mc, MtlGfxState *s) {
    MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:GFX_W height:GFX_H mipmapped:NO];
    cd.storageMode = MTLStorageModePrivate;
    cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    s->colorTex = [mc->dev newTextureWithDescriptor:cd];

    MTLTextureDescriptor *tcd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    tcd.storageMode = MTLStorageModePrivate;
    tcd.usage = MTLTextureUsageRenderTarget;
    s->tinyColorTex = [mc->dev newTextureWithDescriptor:tcd];

    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:GFX_W height:GFX_H mipmapped:NO];
    dd.storageMode = MTLStorageModePrivate;
    dd.usage = MTLTextureUsageRenderTarget;
    s->depthTex = [mc->dev newTextureWithDescriptor:dd];

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:GFX_TEX height:GFX_TEX mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> stgTex = [mc->dev newTextureWithDescriptor:td];
    uint8_t *px = malloc((size_t)GFX_TEX * GFX_TEX * 4);
    fill_pattern_tex(px, GFX_TEX, GFX_TEX);
    [stgTex replaceRegion:MTLRegionMake2D(0, 0, GFX_TEX, GFX_TEX) mipmapLevel:0 withBytes:px bytesPerRow:GFX_TEX * 4];
    free(px);
    td.storageMode = MTLStorageModePrivate;
    s->sampleTex = [mc->dev newTextureWithDescriptor:td];

    id<MTLBuffer> stgVb = [mc->dev newBufferWithBytes:kQuadVerts length:sizeof(kQuadVerts) options:MTLResourceStorageModeShared];
    s->vb = [mc->dev newBufferWithLength:sizeof(kQuadVerts) options:MTLResourceStorageModePrivate];
    id<MTLCommandBuffer> cb = [mc->q commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:stgTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(GFX_TEX, GFX_TEX, 1)
              toTexture:s->sampleTex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    [bl copyFromBuffer:stgVb sourceOffset:0 toBuffer:s->vb destinationOffset:0 size:sizeof(kQuadVerts)];
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}

static RunMetrics mtl_gfx_run(const MtlCtx *mc, MtlGfxState *s, int blendMode, int verify) {
    RunMetrics m = {0};
    int frames = blendMode ? B5_FRAMES : B4_FRAMES;
    int quads = blendMode ? (g_sustained ? B5_QUADS * 4 : B5_QUADS) : (g_sustained ? B4_QUADS * 4 : B4_QUADS);
    float iters = blendMode ? 2.0f : 16.0f;

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = s->colorTex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.12, 1.0);
    if (!blendMode) {
        rpd.depthAttachment.texture = s->depthTex;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.depthAttachment.clearDepth = 1.0;
    }

    id<MTLCommandBuffer> last = nil;
    uint64_t t0 = now_ns();
    for (int f = 0; f < frames; f++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:blendMode ? mc->psoGfxBlend : mc->psoGfxOpaque];
        if (!blendMode) [re setDepthStencilState:mc->dsLessEq];
        [re setVertexBuffer:s->vb offset:0 atIndex:1];
        [re setFragmentTexture:s->sampleTex atIndex:0];
        [re setFragmentSamplerState:mc->samp atIndex:0];
        for (int q = 0; q < quads; q++) {
            VParams vup;
            FParams fup = {{0.95f, 0.90f, 0.85f, 1.0f}, iters, 0, 0, 0};
            if (!blendMode) {
                int qm = q & 15;
                vup.rect[0] = 0.0f; vup.rect[1] = 0.0f; vup.rect[2] = 1.0f; vup.rect[3] = 1.0f;
                vup.color[0] = 0.4f + 0.03f * (float)qm;
                vup.color[1] = 0.5f + 0.02f * (float)qm;
                vup.color[2] = 0.6f + 0.01f * (float)qm;
                vup.color[3] = 1.0f;
            } else {
                int gx = q & 15, gy = (q >> 4) & 15;
                vup.rect[0] = -0.85f + (float)gx * 0.113f;
                vup.rect[1] = -0.85f + (float)gy * 0.113f;
                vup.rect[2] = 0.14f;
                vup.rect[3] = 0.14f;
                vup.color[0] = 0.25f + 0.04f * (float)gx;
                vup.color[1] = 0.25f + 0.04f * (float)gy;
                vup.color[2] = 0.7f - 0.02f * (float)((gx + gy) & 15);
                vup.color[3] = 0.35f;
            }
            [re setVertexBytes:&vup length:sizeof(vup) atIndex:0];
            [re setFragmentBytes:&fup length:sizeof(fup) atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding];
        [cb commit];
        last = cb;
    }
    uint64_t tSub = now_ns();
    [last waitUntilCompleted];
    uint64_t t1 = now_ns();
    m.cpuMs = (double)(tSub - t0) / 1e6;
    m.wallMs = (double)(t1 - t0) / 1e6;
    if (verify) {
        size_t sz = (size_t)GFX_W * GFX_H * 4;
        id<MTLBuffer> stg = [mc->dev newBufferWithLength:sz options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:s->colorTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(GFX_W, GFX_H, 1)
                   toBuffer:stg destinationOffset:0 destinationBytesPerRow:GFX_W * 4 destinationBytesPerImage:sz];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint8_t *px = (const uint8_t *)stg.contents;
        double sum = 0;
        for (size_t i = 0; i < sz; i += 997) sum += px[i];
        m.checksum = sum;
    }
    return m;
}

// ============================================================================
// B6: Micro-Overhead & Pipelining Latency (Sync Round-Trip + Pipelined CBs)
// ============================================================================

static void run_b6(const VkCtx *v, const MtlCtx *mc, VkB1State *vb1, MtlB1State *mb1,
                   VkGfxState *vgfx, MtlGfxState *mgfx) {
    const int N = 300;
    double vkLat[300], mtlLat[300];
    FmaPC tinyPc = {256, 0.99f, 0.005f, 0.0f};
    memcpy(vb1->ubo.mapped, &tinyPc, sizeof(tinyPc));

    // Warmup
    for (int i = 0; i < 10; i++) {
        VkCommandBuffer cb = vb1->cbs[0];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vb1->pipe);
        v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vb1->pl, 0, 1, &vb1->ds, 0, NULL);
        v->CmdDispatch(cb, 1, 1, 1);
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, vb1->fences[0]));
        VK_CHECK(v->WaitForFences(v->dev, 1, &vb1->fences[0], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &vb1->fences[0]));
    }
    for (int i = 0; i < 10; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mc->psoFma];
        [ce setBuffer:mb1->src offset:0 atIndex:0];
        [ce setBuffer:mb1->dst offset:0 atIndex:1];
        [ce setBytes:&tinyPc length:sizeof(tinyPc) atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(256,1,1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }

    // B6a: Sync tiny compute CB round-trip
    for (int i = 0; i < N; i++) {
        uint64_t t0 = now_ns();
        VkCommandBuffer cb = vb1->cbs[0];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vb1->pipe);
        v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vb1->pl, 0, 1, &vb1->ds, 0, NULL);
        v->CmdDispatch(cb, 1, 1, 1);
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, vb1->fences[0]));
        VK_CHECK(v->WaitForFences(v->dev, 1, &vb1->fences[0], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &vb1->fences[0]));
        vkLat[i] = (double)(now_ns() - t0) / 1e3;
    }
    for (int i = 0; i < N; i++) @autoreleasepool {
        uint64_t t0 = now_ns();
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mc->psoFma];
        [ce setBuffer:mb1->src offset:0 atIndex:0];
        [ce setBuffer:mb1->dst offset:0 atIndex:1];
        [ce setBytes:&tinyPc length:sizeof(tinyPc) atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(256,1,1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        mtlLat[i] = (double)(now_ns() - t0) / 1e3;
    }
    qsort(vkLat, N, sizeof(double), cmp_double);
    qsort(mtlLat, N, sizeof(double), cmp_double);
    double vkAvg = 0, mtlAvg = 0;
    for (int i = 0; i < N; i++) { vkAvg += vkLat[i]; mtlAvg += mtlLat[i]; }
    vkAvg /= N; mtlAvg /= N;
    printf("[B6a] Sync tiny compute CB round-trip (N=%d):\n", N);
    printf("      VK : min=%.1f us  p50=%.1f us  p95=%.1f us  avg=%.1f us\n", vkLat[0], vkLat[N/2], vkLat[(N*95)/100], vkAvg);
    printf("      MTL: min=%.1f us  p50=%.1f us  p95=%.1f us  avg=%.1f us  (delta p50=%+.1f us)\n",
           mtlLat[0], mtlLat[N/2], mtlLat[(N*95)/100], mtlAvg, mtlLat[N/2] - vkLat[N/2]);

    // B6b: Pipelined tiny compute CBs (300 CBs in flight)
    int used[B1_RING] = {0};
    uint64_t t0 = now_ns();
    for (int i = 0; i < N; i++) {
        int slot = i % B1_RING;
        if (used[slot]) {
            VK_CHECK(v->WaitForFences(v->dev, 1, &vb1->fences[slot], VK_TRUE, UINT64_MAX));
            VK_CHECK(v->ResetFences(v->dev, 1, &vb1->fences[slot]));
        }
        VkCommandBuffer cb = vb1->cbs[slot];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vb1->pipe);
        v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vb1->pl, 0, 1, &vb1->ds, 0, NULL);
        v->CmdDispatch(cb, 1, 1, 1);
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, vb1->fences[slot]));
        used[slot] = 1;
    }
    for (int i = 0; i < B1_RING; i++) if (used[i]) {
        VK_CHECK(v->WaitForFences(v->dev, 1, &vb1->fences[i], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &vb1->fences[i]));
    }
    double vkPipeCompUs = (double)(now_ns() - t0) / 1e3 / N;

    id<MTLCommandBuffer> last = nil;
    t0 = now_ns();
    for (int i = 0; i < N; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:mc->psoFma];
        [ce setBuffer:mb1->src offset:0 atIndex:0];
        [ce setBuffer:mb1->dst offset:0 atIndex:1];
        [ce setBytes:&tinyPc length:sizeof(tinyPc) atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(256,1,1)];
        [ce endEncoding];
        [cb commit];
        last = cb;
    }
    [last waitUntilCompleted];
    double mtlPipeCompUs = (double)(now_ns() - t0) / 1e3 / N;
    printf("[B6b] Pipelined tiny compute CBs (N=%d):\n", N);
    printf("      VK : %.1f us/CB (%.0f CB/s)\n", vkPipeCompUs, 1e6 / vkPipeCompUs);
    printf("      MTL: %.1f us/CB (%.0f CB/s)  (delta=%+.1f us/CB)\n", mtlPipeCompUs, 1e6 / mtlPipeCompUs, mtlPipeCompUs - vkPipeCompUs);

    // B6c: Pipelined tiny render CBs (1 quad, 64x64 Private target, CLEAR + blend)
    VkClearValue clearC = {.color = {.float32 = {0.05f, 0.08f, 0.12f, 1.0f}}};
    VkViewport vp = {0.0f, 64.0f, 64.0f, -64.0f, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {64, 64}};
    VkDeviceSize vbOff = 0;
    VParams vup = {{0, 0, 1, 1}, {0.5f, 0.6f, 0.7f, 1.0f}};
    FParams fup = {{1, 1, 1, 1}, 1.0f, 0, 0, 0};
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = mgfx->tinyColorTex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.12, 1.0);
    // Warmup tiny render pipelines, framebuffer, and arenas before timing B6c.
    for (int i = 0; i < 8; i++) @autoreleasepool {
        VkCommandBuffer cb = vgfx->cbs[0];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        VkRenderPassBeginInfo rpbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = vgfx->rpBlend, .framebuffer = vgfx->fbTiny, .renderArea = sc, .clearValueCount = 1, .pClearValues = &clearC};
        v->CmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        v->CmdSetViewport(cb, 0, 1, &vp);
        v->CmdSetScissor(cb, 0, 1, &sc);
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vgfx->pipeBlend);
        v->CmdBindVertexBuffers(cb, 0, 1, &vgfx->vb.buf, &vbOff);
        VkDescriptorSet sets[2] = {vgfx->dsV[0], vgfx->dsF[0]};
        uint32_t offs[2] = {0, 0};
        v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vgfx->pl, 0, 2, sets, 2, offs);
        v->CmdDraw(cb, 6, 1, 0, 0);
        v->CmdEndRenderPass(cb);
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, vgfx->fences[0]));
        VK_CHECK(v->WaitForFences(v->dev, 1, &vgfx->fences[0], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &vgfx->fences[0]));
        id<MTLCommandBuffer> mcb = [mc->q commandBuffer];
        id<MTLRenderCommandEncoder> re = [mcb renderCommandEncoderWithDescriptor:rpd];
        [re setViewport:(MTLViewport){0, 0, 64, 64, 0, 1}];
        [re setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
        [re setRenderPipelineState:mc->psoGfxBlend];
        [re setVertexBuffer:mgfx->vb offset:0 atIndex:1];
        [re setFragmentTexture:mgfx->sampleTex atIndex:0];
        [re setFragmentSamplerState:mc->samp atIndex:0];
        [re setVertexBytes:&vup length:sizeof(vup) atIndex:0];
        [re setFragmentBytes:&fup length:sizeof(fup) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        [mcb commit];
        [mcb waitUntilCompleted];
    }
    memset(used, 0, sizeof(used));
    t0 = now_ns();
    for (int i = 0; i < N; i++) {
        int slot = i % GFX_RING;
        if (used[slot]) {
            VK_CHECK(v->WaitForFences(v->dev, 1, &vgfx->fences[slot], VK_TRUE, UINT64_MAX));
            VK_CHECK(v->ResetFences(v->dev, 1, &vgfx->fences[slot]));
        }
        memcpy(vgfx->vUbo[slot].mapped, &vup, sizeof(vup));
        memcpy(vgfx->fUbo[slot].mapped, &fup, sizeof(fup));
        VkCommandBuffer cb = vgfx->cbs[slot];
        VK_CHECK(v->ResetCommandBuffer(cb, 0));
        VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(v->BeginCommandBuffer(cb, &bi));
        VkRenderPassBeginInfo rpbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = vgfx->rpBlend, .framebuffer = vgfx->fbTiny, .renderArea = sc, .clearValueCount = 1, .pClearValues = &clearC};
        v->CmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
        v->CmdSetViewport(cb, 0, 1, &vp);
        v->CmdSetScissor(cb, 0, 1, &sc);
        v->CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vgfx->pipeBlend);
        v->CmdBindVertexBuffers(cb, 0, 1, &vgfx->vb.buf, &vbOff);
        VkDescriptorSet sets[2] = {vgfx->dsV[slot], vgfx->dsF[slot]};
        uint32_t offs[2] = {0, 0};
        v->CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, vgfx->pl, 0, 2, sets, 2, offs);
        v->CmdDraw(cb, 6, 1, 0, 0);
        v->CmdEndRenderPass(cb);
        VK_CHECK(v->EndCommandBuffer(cb));
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        VK_CHECK(v->QueueSubmit(v->queue, 1, &si, vgfx->fences[slot]));
        used[slot] = 1;
    }
    for (int i = 0; i < GFX_RING; i++) if (used[i]) {
        VK_CHECK(v->WaitForFences(v->dev, 1, &vgfx->fences[i], VK_TRUE, UINT64_MAX));
        VK_CHECK(v->ResetFences(v->dev, 1, &vgfx->fences[i]));
    }
    double vkPipeGfxUs = (double)(now_ns() - t0) / 1e3 / N;

    last = nil;
    t0 = now_ns();
    for (int i = 0; i < N; i++) @autoreleasepool {
        id<MTLCommandBuffer> cb = [mc->q commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setViewport:(MTLViewport){0, 0, 64, 64, 0, 1}];
        [re setScissorRect:(MTLScissorRect){0, 0, 64, 64}];
        [re setRenderPipelineState:mc->psoGfxBlend];
        [re setVertexBuffer:mgfx->vb offset:0 atIndex:1];
        [re setFragmentTexture:mgfx->sampleTex atIndex:0];
        [re setFragmentSamplerState:mc->samp atIndex:0];
        [re setVertexBytes:&vup length:sizeof(vup) atIndex:0];
        [re setFragmentBytes:&fup length:sizeof(fup) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        [cb commit];
        last = cb;
    }
    [last waitUntilCompleted];
    double mtlPipeGfxUs = (double)(now_ns() - t0) / 1e3 / N;
    printf("[B6c] Pipelined tiny render CBs (N=%d):\n", N);
    printf("      VK : %.1f us/CB (%.0f CB/s)\n", vkPipeGfxUs, 1e6 / vkPipeGfxUs);
    printf("      MTL: %.1f us/CB (%.0f CB/s)  (delta=%+.1f us/CB)\n", mtlPipeGfxUs, 1e6 / mtlPipeGfxUs, mtlPipeGfxUs - vkPipeGfxUs);
}

// ============================================================================
// Suite runner with interleaved rounds & summary table
// ============================================================================

typedef struct SuiteSummary {
    const char *id;
    const char *name;
    double gpuExecMs;
    double gpuSpanMs;
    double steadyGapMs;
    double vkWallMs;
    double mtlWallMs;
    double vkSteadyLossPct;
    double vkLossPct;
    double mtlVsVkPct;
    double mtlSteadyLossPct;
    double mtlE2eLossPct;
    double vkCheck, mtlCheck;
    double workMetric;
    const char *workUnit;
} SuiteSummary;

static void analyze_cb_gaps(const char *tag, const uint64_t *ts, int ncbs, double periodNs, uint64_t mask,
                            double *steadyGapMsOut, double *preemptMsOut, int *preemptCountOut, int printDiag) {
    double execs[64], gaps[64], cleanGaps[64];
    double sumGap = 0, maxGap = 0, preemptUs = 0;
    int ng = 0, nClean = 0, nPreempt = 0;
    for (int c = 0; c < ncbs && c < 64; c++) {
        execs[c] = (double)((ts[c * 2 + 1] - ts[c * 2]) & mask) * periodNs / 1e3;
        if (c > 0) {
            double g = (double)((ts[c * 2] - ts[(c - 1) * 2 + 1]) & mask) * periodNs / 1e3;
            gaps[ng++] = g;
            sumGap += g;
            if (g > maxGap) maxGap = g;
            if (g > 250.0) {
                preemptUs += g;
                nPreempt++;
            } else {
                cleanGaps[nClean++] = g;
            }
        }
    }
    double steadyUs = 0.0;
    if (nClean > 0) {
        qsort(cleanGaps, (size_t)nClean, sizeof(double), cmp_double);
        double cleanMed = cleanGaps[nClean / 2];
        for (int i = 0; i < nClean; i++) steadyUs += cleanGaps[i];
        steadyUs += (double)nPreempt * cleanMed;
    } else {
        steadyUs = sumGap;
    }
    if (steadyGapMsOut) *steadyGapMsOut = steadyUs / 1e3;
    if (preemptMsOut) *preemptMsOut = preemptUs / 1e3;
    if (preemptCountOut) *preemptCountOut = nPreempt;
    if (!g_diag_gaps || !printDiag) return;
    qsort(gaps, (size_t)ng, sizeof(double), cmp_double);
    printf("  [gaps %s] n=%d exec_med=%.1fus | gap min=%.1f p50=%.1f p90=%.1f max=%.1f sum=%.1fus (steady=%.1fus, preempt=%d/%.1fus)\n",
           tag, ncbs, median_of(execs, ncbs), gaps[0], gaps[ng/2], gaps[(ng*9)/10], maxGap, sumGap,
           steadyUs, nPreempt, preemptUs);
}

static SuiteSummary summarize_rounds(const char *id, const char *name,
                                     const RunMetrics *vr, const RunMetrics *mr, int rounds,
                                     double workNum, int isRate, const char *workUnit) {
    double gExec[25], gSpan[25], gGap[25], vWall[25], mWall[25];
    double vkSteady[25], vkRaw[25], mtlVsVk[25], mtlSteady[25], mtlRaw[25];
    for (int r = 0; r < rounds; r++) {
        gExec[r] = vr[r].gpuExecMs;
        gSpan[r] = vr[r].gpuSpanMs;
        gGap[r] = vr[r].steadyGapMs;
        vWall[r] = vr[r].wallMs;
        mWall[r] = mr[r].wallMs;
        vkSteady[r] = vr[r].steadyGapMs / (vr[r].gpuExecMs + vr[r].steadyGapMs) * 100.0;
        vkRaw[r] = (vr[r].wallMs - vr[r].gpuExecMs) / vr[r].wallMs * 100.0;
        mtlVsVk[r] = (mr[r].wallMs - vr[r].wallMs) / vr[r].wallMs * 100.0;
        mtlSteady[r] = vkSteady[r] + mtlVsVk[r];
        mtlRaw[r] = (mr[r].wallMs - vr[r].gpuExecMs) / mr[r].wallMs * 100.0;
        if (g_diag_gaps) {
            printf("    [%s r%d %s] gpu=%.2f steady=%.2f preempt=%d/%.2f | VK=%.2f MTL=%.2f (cpu=%.2f) vsVK=%+.2f%%\n",
                   id, r, (r & 1) ? "M-V" : "V-M",
                   vr[r].gpuExecMs, vr[r].steadyGapMs, vr[r].preemptCount, vr[r].preemptMs,
                   vr[r].wallMs, mr[r].wallMs, mr[r].cpuMs, mtlVsVk[r]);
        }
    }
    SuiteSummary s = {.id = id, .name = name};
    s.gpuExecMs = median_of(gExec, rounds);
    s.gpuSpanMs = median_of(gSpan, rounds);
    s.steadyGapMs = median_of(gGap, rounds);
    s.vkWallMs = median_of(vWall, rounds);
    s.mtlWallMs = median_of(mWall, rounds);
    // Paired per-round medians prevent cross-clock-tier distortion when GFXCLK shifts between rounds.
    s.vkSteadyLossPct = median_of(vkSteady, rounds);
    s.vkLossPct = median_of(vkRaw, rounds);
    s.mtlVsVkPct = median_of(mtlVsVk, rounds);
    s.mtlSteadyLossPct = median_of(mtlSteady, rounds);
    s.mtlE2eLossPct = median_of(mtlRaw, rounds);
    s.vkCheck = vr[rounds - 1].checksum;
    s.mtlCheck = mr[rounds - 1].checksum;
    s.workMetric = isRate ? (workNum / (s.mtlWallMs / 1e3)) : ((s.mtlWallMs * 1e3) / workNum);
    s.workUnit = workUnit;
    return s;
}

static void print_suite(const SuiteSummary *r) {
    double diff = fabs(r->vkCheck - r->mtlCheck);
    double rel = r->vkCheck != 0.0 ? diff / fabs(r->vkCheck) : diff;
    printf("[%s] %-34s | GPU=%.2f ms | VK=%.2f ms (steady %+.2f%%, raw %+.2f%%) | MTL=%.2f ms (vsVK %+.2f%%, steady %+.2f%%, raw %+.2f%%) | %.1f %s | chk=%.4f/%.4f (%s)\n",
           r->id, r->name, r->gpuExecMs, r->vkWallMs, r->vkSteadyLossPct, r->vkLossPct,
           r->mtlWallMs, r->mtlVsVkPct, r->mtlSteadyLossPct, r->mtlE2eLossPct,
           r->workMetric, r->workUnit, r->vkCheck, r->mtlCheck,
           rel < 0.02 ? "OK" : "MISMATCH!");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        const char *bundlePath = "build/Release/Offscreen/RedNaviMTLDriver.bundle";
        const char *vkLibPath = "build/Release/vk/libvulkan_radeon.dylib";
        const char *suiteFilter = "all";
        int rounds = 5;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--bundle") == 0 && i + 1 < argc) bundlePath = argv[++i];
            else if (strcmp(argv[i], "--vk") == 0 && i + 1 < argc) vkLibPath = argv[++i];
            else if (strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) rounds = atoi(argv[++i]);
            else if (strcmp(argv[i], "--suite") == 0 && i + 1 < argc) suiteFilter = argv[++i];
            else if (strcmp(argv[i], "--diag-gaps") == 0) g_diag_gaps = 1;
            else if (strcmp(argv[i], "--sustained") == 0) g_sustained = 1;
        }
        if (rounds < 1) rounds = 1;
        if (rounds > 25) rounds = 25;

        VkCtx vk;
        vk_init(&vk, vkLibPath);
        MtlCtx mtl;
        mtl_init(&mtl, bundlePath);

        printf("=== RedNavi Efficiency Benchmark ===\n");
        printf("Vulkan Device : %s (vendor=0x%04x dev=0x%04x tsPeriod=%.2f ns uboAlign=%u)\n",
               vk.props.deviceName, vk.props.vendorID, vk.props.deviceID, vk.tsPeriodNs, vk.uboAlign);
        printf("Metal  Device : %s (%s)\n", mtl.dev.name.UTF8String, class_getName(object_getClass(mtl.dev)));
        printf("Rounds        : %d interleaved (median reported)\n\n", rounds);

        int wantB1 = strcmp(suiteFilter, "all") == 0 || strstr(suiteFilter, "B1") != NULL;
        int wantB2 = strcmp(suiteFilter, "all") == 0 || strstr(suiteFilter, "B2") != NULL;
        int wantB3 = strcmp(suiteFilter, "all") == 0 || strstr(suiteFilter, "B3") != NULL;
        int wantB4 = strcmp(suiteFilter, "all") == 0 || strstr(suiteFilter, "B4") != NULL;
        int wantB5 = strcmp(suiteFilter, "all") == 0 || strstr(suiteFilter, "B5") != NULL;
        int wantB6 = strcmp(suiteFilter, "all") == 0 || strstr(suiteFilter, "B6") != NULL;

        SuiteSummary summaries[5];
        int nSum = 0;

        VkB1State vb1; MtlB1State mb1;
        int b1Inited = 0;
        if (wantB1 || wantB6) {
            vk_b1_init(&vk, &vb1);
            mtl_b1_init(&mtl, &mb1);
            b1Inited = 1;
        }
        if (wantB1) {
            // Warmup both (2x on B1 to settle SMU GFXCLK tier)
            vk_b1_run(&vk, &vb1, 0);
            mtl_b1_run(&mtl, &mb1, 0);
            vk_b1_run(&vk, &vb1, 0);
            mtl_b1_run(&mtl, &mb1, 0);
            RunMetrics vRes[25], mRes[25];
            for (int r = 0; r < rounds; r++) {
                if ((r & 1) == 0) {
                    vRes[r] = vk_b1_run(&vk, &vb1, r == rounds - 1);
                    mRes[r] = mtl_b1_run(&mtl, &mb1, r == rounds - 1);
                } else {
                    mRes[r] = mtl_b1_run(&mtl, &mb1, r == rounds - 1);
                    vRes[r] = vk_b1_run(&vk, &vb1, r == rounds - 1);
                }
            }
            const int b1Disp = g_sustained ? B1_DISP_PER_CB * 2 : B1_DISP_PER_CB;
            double totalGflops = (double)B1_N * 512.0 * (double)(b1Disp * B1_CBS) / 1e9;
            SuiteSummary s = summarize_rounds("B1", g_sustained ? "Compute ALU (4M x 256 FMA x 512)" : "Compute ALU (4M x 256 FMA x 256)", vRes, mRes, rounds, totalGflops, 1, "GFLOP/s");
            print_suite(&s);
            summaries[nSum++] = s;
        }

        if (wantB2) {
            VkB2State vb2; MtlB2State mb2;
            vk_b2_init(&vk, &vb2);
            mtl_b2_init(&mtl, &mb2);
            vk_b2_run(&vk, &vb2, 0);
            mtl_b2_run(&mtl, &mb2, 0);
            RunMetrics vRes[25], mRes[25];
            for (int r = 0; r < rounds; r++) {
                if ((r & 1) == 0) {
                    vRes[r] = vk_b2_run(&vk, &vb2, r == rounds - 1);
                    mRes[r] = mtl_b2_run(&mtl, &mb2, r == rounds - 1);
                } else {
                    mRes[r] = mtl_b2_run(&mtl, &mb2, r == rounds - 1);
                    vRes[r] = vk_b2_run(&vk, &vb2, r == rounds - 1);
                }
            }
            double totalGB = (double)B2_VEC4S * 16.0 * 3.0 * (double)(B2_DISP_PER_CB * B2_CBS) / 1e9;
            SuiteSummary s = summarize_rounds("B2", "Compute VRAM BW (64MiB SAXPY x128)", vRes, mRes, rounds, totalGB, 1, "GB/s");
            print_suite(&s);
            summaries[nSum++] = s;
            vk_b2_free(&vk, &vb2);
        }

        if (wantB3) {
            VkB3State vb3; MtlB3State mb3;
            vk_b3_init(&vk, &vb3);
            mtl_b3_init(&mtl, &mb3);
            vk_b3_run(&vk, &vb3, 0);
            mtl_b3_run(&mtl, &mb3, 0);
            RunMetrics vRes[25], mRes[25];
            for (int r = 0; r < rounds; r++) {
                if ((r & 1) == 0) {
                    vRes[r] = vk_b3_run(&vk, &vb3, r == rounds - 1);
                    mRes[r] = mtl_b3_run(&mtl, &mb3, r == rounds - 1);
                } else {
                    mRes[r] = mtl_b3_run(&mtl, &mb3, r == rounds - 1);
                    vRes[r] = vk_b3_run(&vk, &vb3, r == rounds - 1);
                }
            }
            const int b3Disp = g_sustained ? B3_DISP_PER_CB * 4 : B3_DISP_PER_CB;
            SuiteSummary s = summarize_rounds("B3", g_sustained ? "Compute Chain (3072 dep disp)" : "Compute Chain (768 dep dispatches)", vRes, mRes, rounds, (double)(b3Disp * B3_CBS), 0, "us/disp");
            print_suite(&s);
            summaries[nSum++] = s;
            vk_b3_free(&vk, &vb3);
        }

        VkGfxState vgfx; MtlGfxState mgfx;
        int gfxInited = 0;
        if (wantB4 || wantB5 || wantB6) {
            vk_gfx_init(&vk, &vgfx);
            mtl_gfx_init(&mtl, &mgfx);
            gfxInited = 1;
        }
        if (wantB4) {
            vk_gfx_run(&vk, &vgfx, 0, 0);
            mtl_gfx_run(&mtl, &mgfx, 0, 0);
            RunMetrics vRes[25], mRes[25];
            for (int r = 0; r < rounds; r++) {
                if ((r & 1) == 0) {
                    vRes[r] = vk_gfx_run(&vk, &vgfx, 0, r == rounds - 1);
                    mRes[r] = mtl_gfx_run(&mtl, &mgfx, 0, r == rounds - 1);
                } else {
                    mRes[r] = mtl_gfx_run(&mtl, &mgfx, 0, r == rounds - 1);
                    vRes[r] = vk_gfx_run(&vk, &vgfx, 0, r == rounds - 1);
                }
            }
            SuiteSummary s = summarize_rounds("B4", g_sustained ? "Gfx 1080p Shading (64q x 32f)" : "Gfx 1080p Shading (16q x 32f)", vRes, mRes, rounds, (double)B4_FRAMES, 1, "FPS");
            print_suite(&s);
            summaries[nSum++] = s;
        }
        if (wantB5) {
            vk_gfx_run(&vk, &vgfx, 1, 0);
            mtl_gfx_run(&mtl, &mgfx, 1, 0);
            RunMetrics vRes[25], mRes[25];
            for (int r = 0; r < rounds; r++) {
                if ((r & 1) == 0) {
                    vRes[r] = vk_gfx_run(&vk, &vgfx, 1, r == rounds - 1);
                    mRes[r] = mtl_gfx_run(&mtl, &mgfx, 1, r == rounds - 1);
                } else {
                    mRes[r] = mtl_gfx_run(&mtl, &mgfx, 1, r == rounds - 1);
                    vRes[r] = vk_gfx_run(&vk, &vgfx, 1, r == rounds - 1);
                }
            }
            const int b5Quads = g_sustained ? B5_QUADS * 4 : B5_QUADS;
            SuiteSummary s = summarize_rounds("B5", g_sustained ? "Gfx High-Draw Blend (1024q x 32f)" : "Gfx High-Draw Blend (256q x 32f)", vRes, mRes, rounds, (double)(b5Quads * B5_FRAMES), 0, "us/draw");
            print_suite(&s);
            summaries[nSum++] = s;
        }
        if (wantB6) {
            printf("\n");
            run_b6(&vk, &mtl, &vb1, &mb1, &vgfx, &mgfx);
        }

        if (nSum > 0) {
            double avgVkSteady = 0, avgVkLoss = 0, avgMtlVsVk = 0, avgMtlSteady = 0, avgMtlE2e = 0;
            double maxMtlVsVk = -1e9, maxMtlSteady = -1e9, maxMtlE2e = -1e9;
            for (int i = 0; i < nSum; i++) {
                avgVkSteady += summaries[i].vkSteadyLossPct;
                avgVkLoss += summaries[i].vkLossPct;
                avgMtlVsVk += summaries[i].mtlVsVkPct;
                avgMtlSteady += summaries[i].mtlSteadyLossPct;
                avgMtlE2e += summaries[i].mtlE2eLossPct;
                if (summaries[i].mtlVsVkPct > maxMtlVsVk) maxMtlVsVk = summaries[i].mtlVsVkPct;
                if (summaries[i].mtlSteadyLossPct > maxMtlSteady) maxMtlSteady = summaries[i].mtlSteadyLossPct;
                if (summaries[i].mtlE2eLossPct > maxMtlE2e) maxMtlE2e = summaries[i].mtlE2eLossPct;
            }
            printf("\n=== Summary (%d sustained suites) ===\n", nSum);
            printf("Mean VK  Driver Loss vs GPU : steady %+.2f%%  (raw incl. desktop preempt %+.2f%%)\n", avgVkSteady / nSum, avgVkLoss / nSum);
            printf("Mean MTL vs VK Overhead     : %+.2f%%  (max %+.2f%%)\n", avgMtlVsVk / nSum, maxMtlVsVk);
            printf("Mean MTL Steady Loss vs GPU : %+.2f%%  (max %+.2f%%; raw incl. preempt %+.2f%%, max %+.2f%%)\n",
                   avgMtlSteady / nSum, maxMtlSteady, avgMtlE2e / nSum, maxMtlE2e);
        }

        if (gfxInited) vk_gfx_free(&vk, &vgfx);
        if (b1Inited) vk_b1_free(&vk, &vb1);
        vk_shutdown(&vk);
    }
    return 0;
}
