// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

/*
 * How fast do pixels travel between host memory and the card, in each direction and for each host-visible memory type?
 *
 * A compositor that takes its windows from CPU memory uploads a surface per frame and, when the result has to be visible to the
 * CPU, reads one back. This program times the four steps of that for one 1920x1080 four-byte image and every HOST_VISIBLE memory
 * type of the card: the CPU write into the buffer, the card's copy of the buffer into the image (vkCmdCopyBufferToImage), the
 * card's copy of the image into the buffer (vkCmdCopyImageToBuffer) and the CPU read of the buffer. The times of the card are the
 * wall time from vkQueueSubmit to the fence and, when the queue has timestamps, the time between two timestamps around the copy.
 * A second upload goes through a device-local buffer (vkCmdCopyBuffer host -> card, then buffer -> image), which separates the
 * cost of fetching host memory from the cost of the copy into an image. What is read back is compared with what was written.
 *
 *   clang -O2 -arch x86_64 -I<vulkan headers> test/vk_xfer.c -L<loader> -lvulkan -o vk_xfer
 *   ./vk_xfer [iterations] [width height]      exit status 0 when every read-back matched
 *   ./vk_xfer probe [seconds]                  how long is the graphics queue busy with the work of other programs?
 *
 * The probe submits empty command buffers back to back. The queue runs work in the order it arrives, so an empty one that is
 * submitted while another program's work runs is done when that work is done: every probe that took longer than 0.25 ms is
 * printed with the CLOCK_MONOTONIC time of its submit (the clock of RedNaviMTL's pipeline trace) and how long it waited.
 */
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { fprintf(stderr, "%s:%d: %s = %d\n", __FILE__, __LINE__, #x, (int)r_); exit(2); } } while (0)

static VkDevice dev;
static VkQueue queue;
static VkCommandBuffer cb;
static VkFence fence;
static VkQueryPool queries;
static VkPhysicalDeviceMemoryProperties mp;
static double ts_period_ns;
static int have_ts;

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}
static int cmp_double(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static double median(double *v, int n) { qsort(v, (size_t)n, sizeof(*v), cmp_double); return v[n / 2]; }

typedef struct { VkBuffer buf; VkDeviceMemory mem; void *map; } buffer;

static buffer make_buffer(VkDeviceSize size, uint32_t type, int map) {
    buffer b = {0};
    const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    CHECK(vkCreateBuffer(dev, &bi, NULL, &b.buf));
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(dev, b.buf, &mr);
    if (!(mr.memoryTypeBits & (1u << type))) { vkDestroyBuffer(dev, b.buf, NULL); b.buf = VK_NULL_HANDLE; return b; }
    const VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = type};
    if (vkAllocateMemory(dev, &ai, NULL, &b.mem) != VK_SUCCESS) { vkDestroyBuffer(dev, b.buf, NULL); b.buf = VK_NULL_HANDLE; return b; }
    CHECK(vkBindBufferMemory(dev, b.buf, b.mem, 0));
    if (map) CHECK(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.map));
    return b;
}
static void free_buffer(buffer *b) {
    if (b->buf) vkDestroyBuffer(dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(dev, b->mem, NULL);
}

static void begin(void) {
    CHECK(vkResetCommandBuffer(cb, 0));
    const VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cb, &bi));
    if (have_ts) {
        vkCmdResetQueryPool(cb, queries, 0, 2);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, queries, 0);
    }
}
// Ends the recording, submits and waits. *wall is submit to fence; *gpu is the time between the two timestamps (or -1).
static void run(double *wall, double *gpu) {
    if (have_ts) vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, queries, 1);
    CHECK(vkEndCommandBuffer(cb));
    CHECK(vkResetFences(dev, 1, &fence));
    const VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    const double t0 = now_ms();
    CHECK(vkQueueSubmit(queue, 1, &si, fence));
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull));
    *wall = now_ms() - t0;
    *gpu = -1;
    if (have_ts) {
        uint64_t t[2] = {0, 0};
        if (vkGetQueryPoolResults(dev, queries, 0, 2, sizeof(t), t, sizeof(t[0]), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            *gpu = (double)(t[1] - t[0]) * ts_period_ns / 1e6;
    }
}

int main(int argc, char **argv) {
    const int probe = argc > 1 && !strcmp(argv[1], "probe");
    const int iters = probe ? 1 : argc > 1 ? atoi(argv[1]) : 30;
    const uint32_t w = argc > 3 ? (uint32_t)atoi(argv[2]) : 1920, h = argc > 3 ? (uint32_t)atoi(argv[3]) : 1080;
    const VkDeviceSize bytes = (VkDeviceSize)w * h * 4;
    if (iters < 1 || iters > 1000 || !w || !h) return 2;

    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1};
    const VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, NULL, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd;
    VkResult er = vkEnumeratePhysicalDevices(inst, &n, &pd);
    if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || n == 0) { fprintf(stderr, "no device\n"); return 2; }
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(pd, &props);
    ts_period_ns = props.limits.timestampPeriod;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    uint32_t nq = 16, family = UINT32_MAX;
    VkQueueFamilyProperties qf[16];
    vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
    for (uint32_t i = 0; i < nq; i++) if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { family = i; break; }
    if (family == UINT32_MAX) { fprintf(stderr, "no graphics queue\n"); return 2; }
    have_ts = qf[family].timestampValidBits != 0;
    const float prio = 1;
    const VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &prio};
    const VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
    CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
    vkGetDeviceQueue(dev, family, 0, &queue);
    const VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    VkCommandPool pool;
    CHECK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
    const VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cb));
    const VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(vkCreateFence(dev, &fci, NULL, &fence));
    if (have_ts) {
        const VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
        CHECK(vkCreateQueryPool(dev, &qpi, NULL, &queries));
    }
    if (probe) {
        const double seconds = argc > 2 ? atof(argv[2]) : 5;
        double wall, gpu;
        unsigned long count = 0, blocked = 0;
        const double end = now_ms() + seconds * 1e3;
        while (now_ms() < end) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            begin();
            run(&wall, &gpu);
            count++;
            if (wall > 0.25) {
                blocked++;
                printf("probe submit_mono_ns=%llu waited_ms=%.3f\n", (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec, wall);
            }
        }
        printf("%lu probes in %.1f s, %lu waited longer than 0.25 ms\n", count, seconds, blocked);
        return 0;
    }
    printf("%s, %ux%u, %.2f MiB per copy, %d iterations, medians in ms (wall = submit to fence, gpu = timestamps%s)\n",
           props.deviceName, w, h, bytes / 1048576.0, iters, have_ts ? "" : ", not available");

    const VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
        .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VkImage img;
    CHECK(vkCreateImage(dev, &ii, NULL, &img));
    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(dev, img, &imr);
    uint32_t local = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((imr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
            !(mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { local = i; break; }
    if (local == UINT32_MAX) { fprintf(stderr, "no device-local type\n"); return 2; }
    const VkMemoryAllocateInfo iai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = imr.size, .memoryTypeIndex = local};
    VkDeviceMemory imem;
    CHECK(vkAllocateMemory(dev, &iai, NULL, &imem));
    CHECK(vkBindImageMemory(dev, img, imem, 0));
    buffer vram = make_buffer(bytes, local, 0);
    if (!vram.buf) { fprintf(stderr, "no device-local buffer\n"); return 2; }

    double wall, gpu;
    begin();
    const VkImageMemoryBarrier to_general = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_general);
    run(&wall, &gpu);
    begin();
    run(&wall, &gpu);
    printf("empty submit: wall %.3f gpu %.3f\n", wall, gpu);

    uint8_t *src = malloc(bytes), *back = malloc(bytes);
    double *t = malloc(sizeof(double) * (size_t)iters * 12);
    if (!src || !back || !t) return 2;
    const VkBufferImageCopy whole = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    const VkBufferCopy flat = {.size = bytes};
    int bad = 0;
    for (uint32_t type = 0; type < mp.memoryTypeCount; type++) {
        const VkMemoryPropertyFlags f = mp.memoryTypes[type].propertyFlags;
        if (!(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
        buffer b = make_buffer(bytes, type, 1);
        printf("type %u heap %u (%llu MiB):%s%s%s%s\n", type, mp.memoryTypes[type].heapIndex,
               (unsigned long long)(mp.memoryHeaps[mp.memoryTypes[type].heapIndex].size >> 20),
               f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? " device-local" : " host", f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " coherent" : "",
               f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " cached" : " write-combined", b.buf ? "" : "  (cannot back a buffer, skipped)");
        if (!b.buf) continue;
        int mismatches = 0;
        for (int i = 0; i < iters; i++) {
            for (VkDeviceSize k = 0; k < bytes; k += 4) *(uint32_t *)(src + k) = (uint32_t)(k * 2654435761u) ^ ((uint32_t)i << 24) ^ type;
            double t0 = now_ms();
            memcpy(b.map, src, bytes);
            t[i * 12 + 0] = now_ms() - t0;
            begin();
            vkCmdCopyBufferToImage(cb, b.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
            run(&t[i * 12 + 1], &t[i * 12 + 2]);
            memset(b.map, 0, 4096);
            begin();
            vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, b.buf, 1, &whole);
            run(&t[i * 12 + 3], &t[i * 12 + 4]);
            t0 = now_ms();
            memcpy(back, b.map, bytes);
            t[i * 12 + 5] = now_ms() - t0;
            if (memcmp(back, src, bytes)) mismatches++;
            // The same upload in two steps: host buffer -> card buffer, card buffer -> image.
            for (VkDeviceSize k = 0; k < bytes; k += 4096) src[k] ^= 0x5a;
            memcpy(b.map, src, bytes);
            begin();
            vkCmdCopyBuffer(cb, b.buf, vram.buf, 1, &flat);
            run(&t[i * 12 + 6], &t[i * 12 + 7]);
            begin();
            vkCmdCopyBufferToImage(cb, vram.buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
            run(&t[i * 12 + 8], &t[i * 12 + 9]);
            begin();
            vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, vram.buf, 1, &whole);
            vkCmdCopyBuffer(cb, vram.buf, b.buf, 1, &flat);
            run(&t[i * 12 + 10], &t[i * 12 + 11]);
            memcpy(back, b.map, bytes);
            if (memcmp(back, src, bytes)) mismatches++;
        }
        static const char *const names[12] = {"cpu write", "upload buffer->image wall", "upload buffer->image gpu", "readback image->buffer wall",
            "readback image->buffer gpu", "cpu read", "host buffer->card buffer wall", "host buffer->card buffer gpu", "card buffer->image wall",
            "card buffer->image gpu", "image->card buffer->host buffer wall", "image->card buffer->host buffer gpu"};
        for (int k = 0; k < 12; k++) {
            double col[1000];
            for (int i = 0; i < iters; i++) col[i] = t[i * 12 + k];
            const double m = median(col, iters);
            if (m < 0) continue;
            printf("  %-38s %7.3f ms  %7.2f GiB/s\n", names[k], m, m > 0 ? bytes / 1073741824.0 / (m / 1e3) : 0.0);
        }
        printf("  read-back mismatches: %d of %d\n", mismatches, iters * 2);
        bad += mismatches;
        free_buffer(&b);
    }
    return bad ? 1 : 0;
}
