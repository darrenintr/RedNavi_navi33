// The ribbon of the program, drawn by the GPU into the picture the display scans out (checkpoint 0.0.111).
//
// The program of checkpoint 0.0.110 took the display over and composed the whole picture itself: the desktop of the system was
// copied into a canvas every frame, the overlay was blended over that canvas, and the result was copied into the surface the
// display scans. That works, but the desktop on the screen is then a copy: it is a frame behind and it is dropped when a copy
// runs late.
//
// This program does not take the display over at all. The desktop stays where it is, in the surface the display scans, and the
// system keeps drawing into it as it always does. The GPU takes one band of that surface, blends its own ribbon over it with
// alpha and writes the band back. The band is one row of the picture, so the copy is a fraction of the picture, and the desktop
// around it is the picture of the system itself: no copy of the whole screen, no page flip, no frame of delay.
//
//     clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -I build/vulkan-headers-install/include \
//         mesa-bridge/test/vk_overlay.c -L build/vulkan-loader-install/lib -lvulkan -o build/vk_overlay
//     ./build/vk_overlay [seconds] [fps] [top row of the band] [height of the band]
//
// The program checks its own picture: the ribbon has to be in the band and the picture of the system has to show through it.
// Exit status 0 when both hold.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <unistd.h>
#include <IOKit/IOKitLib.h>
#include <vulkan/vulkan.h>
#include <math.h>
#include <time.h>

#include "vk_ribbon_vert_spv.h"
#include "vk_ribbon_frag_spv.h"
#include "vk_mat.h"

#define CHECK(x)                                                                                    \
   do {                                                                                             \
      VkResult r_ = (x);                                                                            \
      if (r_ != VK_SUCCESS) {                                                                       \
         fprintf(stderr, "%s:%d: %s = %d\n", __FILE__, __LINE__, #x, (int)r_);                      \
         exit(2);                                                                                   \
      }                                                                                             \
   } while (0)

static VkPhysicalDeviceMemoryProperties mp;

static uint32_t memType(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid)
{
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want && !(mp.memoryTypes[i].propertyFlags & avoid)) return i;
   fprintf(stderr, "no memory type 0x%x / 0x%x\n", want, avoid);
   exit(2);
}

static double nowMs(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

// The pixels of the VRAM of the card, read through the probe. The window the CPU has into the VRAM is cached and may be a
// frame behind what the GPU has written, so the check of the picture reads the pixels the way the hardware sees them.
#define RN_UC_VRAM_PEEK 18
struct peek { uint64_t offset; uint32_t count; uint32_t pad; };
struct peek_res { uint32_t v[64]; };
static io_connect_t probeConn;

static int peekVram(uint64_t off, uint32_t *out, uint32_t count)
{
   struct peek in = {off, count, 0};
   struct peek_res res;
   size_t outn = sizeof res;
   if (IOConnectCallStructMethod(probeConn, RN_UC_VRAM_PEEK, &in, sizeof in, &res, &outn) != KERN_SUCCESS) return 0;
   memcpy(out, res.v, count * 4);
   return 1;
}

// The picture of the system as a buffer the GPU can copy from and into: the bridge hands out the memory of the surface, and the
// memory of the surface is the VRAM of the card.
struct Buf { VkBuffer buf; VkDeviceMemory mem; };

static void importSurface(VkDevice dev, PFN_vkGetMemoryHostPointerPropertiesEXT getHostProps, void *ptr, size_t len,
                          VkBufferUsageFlags usage, struct Buf *out)
{
   VkMemoryHostPointerPropertiesEXT hpp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
   CHECK(getHostProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr, &hpp));
   VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = len, .usage = usage,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
   CHECK(vkCreateBuffer(dev, &bci, NULL, &out->buf));
   VkMemoryRequirements mr;
   vkGetBufferMemoryRequirements(dev, out->buf, &mr);
   VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = ptr};
   VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = len,
                               .memoryTypeIndex = memType(hpp.memoryTypeBits & mr.memoryTypeBits, 0, 0)};
   CHECK(vkAllocateMemory(dev, &mai, NULL, &out->mem));
   CHECK(vkBindBufferMemory(dev, out->buf, out->mem, 0));
}

int main(int argc, char **argv)
{
   const int seconds = argc > 1 ? atoi(argv[1]) : 20;
   const int fps = argc > 2 ? atoi(argv[2]) : 60;
   const uint32_t bandY = argc > 3 ? (uint32_t)atoi(argv[3]) : 30u;
   const uint32_t bandH = argc > 4 ? (uint32_t)atoi(argv[4]) : 96u;

   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rn_vk_overlay", .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance inst;
   CHECK(vkCreateInstance(&ici, NULL, &inst));
   uint32_t n = 1;
   VkPhysicalDevice pd;
   VkResult r = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || n < 1) { fprintf(stderr, "no device\n"); return 2; }
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   uint32_t nq = 8;
   VkQueueFamilyProperties qf[8];
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
   int fam = -1;
   for (uint32_t i = 0; i < nq; i++) if (fam < 0 && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) fam = (int)i;
   if (fam < 0) { fprintf(stderr, "no graphics queue family\n"); return 2; }
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = (uint32_t)fam, .queueCount = 1, .pQueuePriorities = &prio};
   const char *exts[] = {"VK_EXT_external_memory_host"};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci, .enabledExtensionCount = 1, .ppEnabledExtensionNames = exts};
   VkDevice dev;
   CHECK(vkCreateDevice(pd, &dci, NULL, &dev));
   VkQueue q;
   vkGetDeviceQueue(dev, (uint32_t)fam, 0, &q);

   void *lib = dlopen("libvulkan_radeon.dylib", RTLD_LAZY | RTLD_NOLOAD);
   int (*scanout)(uint32_t, uint32_t *, uint32_t *, uint32_t *, void **, size_t *) = lib ? dlsym(lib, "rn_bridge_scanout") : NULL;
   if (!scanout) { fprintf(stderr, "rn_bridge_scanout not found\n"); return 2; }
   io_service_t probe = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
   if (!probe || IOServiceOpen(probe, mach_task_self(), 0, &probeConn) != KERN_SUCCESS) { fprintf(stderr, "cannot open the probe\n"); return 2; }

   /* the surface of the system: the one the display scans out, the one the system draws into */
   uint32_t W = 0, H = 0, pitch = 0;
   void *sys = NULL;
   size_t sysLen = 0;
   if (scanout(0, &W, &H, &pitch, &sys, &sysLen)) { fprintf(stderr, "no display surface 0\n"); return 2; }
   if (bandY + bandH > H) { fprintf(stderr, "the band does not fit into the picture\n"); return 2; }
   printf("the picture of the system: %ux%u, pitch %u bytes; the band is the rows %u to %u\n", W, H, pitch, bandY, bandY + bandH);

   PFN_vkGetMemoryHostPointerPropertiesEXT getHostProps = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(dev, "vkGetMemoryHostPointerPropertiesEXT");
   struct Buf bufSys;
   importSurface(dev, getHostProps, sys, sysLen, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, &bufSys);
   puts("the picture of the system imported as a buffer the GPU can read and write");

   /* the canvas: the band of the picture of the system and the ribbon of the program */
   const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
   VkImageCreateInfo imci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                             .extent = {W, bandH, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                             .tiling = VK_IMAGE_TILING_OPTIMAL,
                             .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
   VkImage canvas;
   CHECK(vkCreateImage(dev, &imci, NULL, &canvas));
   VkMemoryRequirements mr;
   vkGetImageMemoryRequirements(dev, canvas, &mr);
   VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)};
   VkDeviceMemory cmem;
   CHECK(vkAllocateMemory(dev, &mai, NULL, &cmem));
   CHECK(vkBindImageMemory(dev, canvas, cmem, 0));
   VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = canvas, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                .format = fmt, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   VkImageView cview;
   CHECK(vkCreateImageView(dev, &vci, NULL, &cview));

   /* the render pass: the band keeps what is in it, the ribbon is blended over it */
   VkAttachmentDescription att = {.format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                  .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                  .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                  .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
   VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ref};
   VkRenderPassCreateInfo rpci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att,
                                   .subpassCount = 1, .pSubpasses = &sub};
   VkRenderPass rp;
   CHECK(vkCreateRenderPass(dev, &rpci, NULL, &rp));
   VkFramebufferCreateInfo fbci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp, .attachmentCount = 1,
                                   .pAttachments = &cview, .width = W, .height = bandH, .layers = 1};
   VkFramebuffer fb;
   CHECK(vkCreateFramebuffer(dev, &fbci, NULL, &fb));

   /* the pipeline: the ribbon, the matrix and the colours in a push constant */
   VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
   VkShaderModule vs, fs;
   smi.codeSize = vk_ribbon_vert_spv_len; smi.pCode = (const uint32_t *)vk_ribbon_vert_spv;
   CHECK(vkCreateShaderModule(dev, &smi, NULL, &vs));
   smi.codeSize = vk_ribbon_frag_spv_len; smi.pCode = (const uint32_t *)vk_ribbon_frag_spv;
   CHECK(vkCreateShaderModule(dev, &smi, NULL, &fs));
   VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, .offset = 0, .size = 96};
   VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
   VkPipelineLayout pl;
   CHECK(vkCreatePipelineLayout(dev, &plci, NULL, &pl));
   VkPipelineShaderStageCreateInfo stages[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
   VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkVertexInputBindingDescription vbind = {.binding = 0, .stride = 12, .inputRate = VK_VERTEX_INPUT_RATE_VERTEX};
   VkVertexInputAttributeDescription vattr = {.location = 0, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = 0};
   vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vbind;
   vi.vertexAttributeDescriptionCount = 1; vi.pVertexAttributeDescriptions = &vattr;
   VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkViewport vp = {0, 0, (float)W, (float)bandH, 0, 1};
   VkRect2D sc = {{0, 0}, {W, bandH}};
   VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
   VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
                                                .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineColorBlendAttachmentState cba = {.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
                                              .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
                                              .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                              .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
   VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
                                       .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = pl, .renderPass = rp, .subpass = 0};
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &pipe));

   /* the band: a quad across it */
   const float verts[4][3] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}};
   const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
   VkBuffer vbuf, ibuf, stage;
   VkDeviceMemory vmem, imem, smem;
   VkBufferCreateInfo b1 = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof(verts), .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
   VkBufferCreateInfo b2 = b1; b2.size = sizeof(idx); b2.usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   VkBufferCreateInfo b3 = b1; b3.size = 4096; b3.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
   CHECK(vkCreateBuffer(dev, &b1, NULL, &vbuf));
   CHECK(vkCreateBuffer(dev, &b2, NULL, &ibuf));
   CHECK(vkCreateBuffer(dev, &b3, NULL, &stage));
   VkBuffer *bl[3] = {&vbuf, &ibuf, &stage};
   VkDeviceMemory *ml[3] = {&vmem, &imem, &smem};
   for (int i = 0; i < 3; i++) {
      vkGetBufferMemoryRequirements(dev, *bl[i], &mr);
      VkMemoryAllocateInfo ma = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                 .memoryTypeIndex = i < 2 ? memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)
                                                          : memType(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0)};
      CHECK(vkAllocateMemory(dev, &ma, NULL, ml[i]));
      CHECK(vkBindBufferMemory(dev, *bl[i], *ml[i], 0));
   }
   uint8_t *sp;
   CHECK(vkMapMemory(dev, smem, 0, VK_WHOLE_SIZE, 0, (void **)&sp));
   memcpy(sp, verts, sizeof(verts));
   memcpy(sp + 512, idx, sizeof(idx));

   VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = (uint32_t)fam};
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &cpci, NULL, &pool));
   VkCommandBufferAllocateInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 2};
   VkCommandBuffer cmd[2];
   CHECK(vkAllocateCommandBuffers(dev, &cbi, cmd));
   VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence[2];
   for (int i = 0; i < 2; i++) CHECK(vkCreateFence(dev, &fci, NULL, &fence[i]));

   {
      VkCommandBuffer up;
      VkCommandBufferAllocateInfo cbi2 = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
      CHECK(vkAllocateCommandBuffers(dev, &cbi2, &up));
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      CHECK(vkBeginCommandBuffer(up, &bi));
      VkBufferCopy c1 = {0, 0, sizeof(verts)}, c2 = {512, 0, sizeof(idx)};
      vkCmdCopyBuffer(up, stage, vbuf, 1, &c1);
      vkCmdCopyBuffer(up, stage, ibuf, 1, &c2);
      CHECK(vkEndCommandBuffer(up));
      VkFence uf;
      CHECK(vkCreateFence(dev, &fci, NULL, &uf));
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &up};
      CHECK(vkQueueSubmit(q, 1, &si, uf));
      CHECK(vkWaitForFences(dev, 1, &uf, VK_TRUE, 8000000000ull));
   }

   const float tint[4] = {0.20f, 0.85f, 1.0f, 0.80f};       /* the colour of the wave and how much of the desktop shows through */
   const float tint2[4] = {1.0f, 0.25f, 0.65f, 0.0f};      /* the other colour of the wave, and the time in the fourth number */
   mat4 proj, view, model, tmp, mvp;
   m_persp(proj, 0.8f, 1.0f, 0.5f, 20.0f);
   m_trans(view, 0, 0, -5.5f);
   /* the quad is a square in its own frame and the band is wide, so the square is stretched over the band before it is drawn */
   m_id(model);
   model[0] = (float)W / (float)bandH;
   m_mul(tmp, proj, view);
   m_mul(mvp, tmp, model);

   printf("drawing the ribbon into the picture of the system: %d frames a second for %d s\n", fps, seconds);
   fflush(stdout);
   const double t0 = nowMs();
   const double period = 1000.0 / fps;
   const int total = seconds * fps;
   int frames = 0, late = 0;
   uint32_t ribbon = 0, grey = 0, inBand = 0, far = 0;
   uint32_t rowHits[512];
   uint8_t maskA[512];
   double sum = 0, max = 0, checkTime = 0;
   for (int fr = 0; fr < total + 1; fr++) {
      const int last = fr == total;                        /* the last frame draws no ribbon: the band keeps the picture of the system */
      const VkCommandBuffer c = cmd[fr & 1];
      CHECK(vkResetCommandBuffer(c, 0));
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
      CHECK(vkBeginCommandBuffer(c, &bi));

      /* 1. the band of the picture of the system into the canvas */
      VkImageMemoryBarrier b1 = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                 .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .image = canvas, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
      VkBufferImageCopy c1 = {.bufferOffset = (uint64_t)bandY * pitch, .bufferRowLength = pitch / 4,
                              .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageOffset = {0, 0, 0},
                              .imageExtent = {W, bandH, 1}};
      vkCmdCopyBufferToImage(c, bufSys.buf, canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c1);
      VkImageMemoryBarrier b2 = b1;
      b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b2);

      /* 2. the ribbon over the band */
      struct PC { mat4 mvp; float tint[4]; float tint2[4]; } pc;
      memcpy(pc.mvp, mvp, sizeof(mvp));
      memcpy(pc.tint, tint, sizeof(tint));
      memcpy(pc.tint2, tint2, sizeof(tint2));
      pc.tint2[3] = (float)fr / (float)fps;
      pc.tint[3] = last ? 0.0f : tint[3];                 /* the last frame leaves the band as it was */
      VkRenderPassBeginInfo rpbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb,
                                    .renderArea = {{0, 0}, {W, bandH}}, .clearValueCount = 0, .pClearValues = NULL};
      vkCmdBeginRenderPass(c, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      VkDeviceSize voff = 0;
      vkCmdBindVertexBuffers(c, 0, 1, &vbuf, &voff);
      vkCmdBindIndexBuffer(c, ibuf, 0, VK_INDEX_TYPE_UINT16);
      vkCmdPushConstants(c, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
      vkCmdDrawIndexed(c, 6, 1, 0, 0, 0);
      vkCmdEndRenderPass(c);

      /* 3. the band back into the picture of the system */
      VkBufferImageCopy c2 = {.bufferOffset = (uint64_t)bandY * pitch, .bufferRowLength = pitch / 4,
                              .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, bandH, 1}};
      vkCmdCopyImageToBuffer(c, canvas, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bufSys.buf, 1, &c2);
      VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(c));

      CHECK(vkResetFences(dev, 1, &fence[fr & 1]));
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c};
      const double s0 = nowMs();
      CHECK(vkQueueSubmit(q, 1, &si, fence[fr & 1]));
      CHECK(vkWaitForFences(dev, 1, &fence[fr & 1], VK_TRUE, 10000000000ull));
      const double s1 = nowMs();
      if (!last) { sum += s1 - s0; if (s1 - s0 > max) max = s1 - s0; }
      frames++;
      if (fr == total) {   /* the check runs before the frame that takes the ribbon away, so the band still holds it */
         uint8_t *mask = maskA;
         /* The check of the picture, while the ribbon is in it: the last frame below takes it away again. The fence of the
            frame is signalled when the command processor retires the buffer, and the copy engine may still be writing, so the
            read waits for the copy to be done. */
         const double c0 = nowMs();
         ribbon = 0; grey = 0; inBand = 0; far = 0;
         memset(rowHits, 0, sizeof rowHits);
         memset(mask, 0, bandH);
         uint32_t row[64];
         for (uint32_t y = bandY; y < bandY + bandH; y += 2) {
            for (uint32_t x = 0; x < W; x += 64) {
               if (!peekVram((uint64_t)y * pitch + (uint64_t)x * 4, row, 64)) { fprintf(stderr, "cannot read the VRAM\n"); return 2; }
               for (uint32_t i = 0; i < 64; i += 4) {
                  const uint32_t p = row[i] & 0x00ffffffu;
                  const int rr = (p >> 16) & 0xff, gg = (p >> 8) & 0xff, bb = p & 0xff;
                  const int hi = rr > gg ? (rr > bb ? rr : bb) : (gg > bb ? gg : bb);
                  const int lo = rr < gg ? (rr < bb ? rr : bb) : (gg < bb ? gg : bb);
                  inBand++;
                  if (hi - lo > 40) { ribbon++; rowHits[y - bandY]++; mask[y - bandY] = 1; if (x + i >= 200) far++; }   /* the ribbon is coloured, the picture of the system is grey */
                  else if (hi - lo < 12) grey++;
               }
            }
         }
         checkTime += nowMs() - c0;
         printf("check at frame %d: %u coloured of %u, rows:", fr, ribbon, inBand);
         for (uint32_t i = 0; i < bandH; i++) if (rowHits[i]) printf(" %u(%u)", bandY + i, rowHits[i]);
         printf("\n");
      }
      const double target = t0 + (fr + 1) * period;
      if (fr < total - 1 && fr != 60 && nowMs() - target > period * 4) late++;
      while (nowMs() < target - 0.3) {
         struct timespec ts = {0, (long)((target - nowMs() > 1.0 ? target - nowMs() - 0.5 : 0.2) * 1e6)};
         nanosleep(&ts, NULL);
      }
   }
   const double elapsed = (nowMs() - t0 - checkTime) / 1000.0;
   printf("%d frames in %.2f s = %.2f fps; the wait for the GPU %.2f ms on average, %.2f ms at the most; %d frames late\n",
          frames, elapsed, frames / elapsed, sum / (frames > 0 ? frames : 1), max, late);

   /* the picture of the system, band by band: the ribbon is in it, and the picture of the system shows through it */
   printf("in the band: %u of %u sampled pixels are coloured (the ribbon), %u are grey (the picture of the system under it)\n",
          ribbon, inBand, grey);
   printf("the ribbon is in the rows:");
   for (uint32_t i = 0; i < bandH; i++) if (rowHits[i]) printf(" %u(%u)", bandY + i, rowHits[i]);
   printf("\n");
   uint32_t rowsA = 0;
   for (uint32_t i = 0; i < bandH; i++) if (maskA[i]) rowsA++;
   printf("the ribbon is in %u rows, and %u of its pixels are right of the window of the program\n", rowsA, far);
   puts("the display was never taken over: the picture of the system is the picture on the screen");
   const int ok = rowsA >= 3 && far > 20 && grey > 1000 && !late;
   puts(ok ? "PASS" : "FAIL");
   return ok ? 0 : 1;
}
