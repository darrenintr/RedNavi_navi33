// The picture on the screen, composed by the GPU (checkpoint 0.0.110).
//
// The system draws its desktop into the surface the display scans out (surface 0). A program that wants to put its own
// picture on the screen takes the display over (checkpoint 0.0.107) and then composes the picture itself: the surface of
// the system is copied into a canvas, the canvas is the destination of a render pass that draws the program's own picture
// over it with alpha, and the result is copied into the surface the display scans (surfaces 1 and 2).
//
// Every step of that is the GPU: the copy of the desktop, the drawing of the overlay and the blending of the two. The
// system cannot paint over the result, because the system paints into surface 0, which the display does not scan any more.
//
//     clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -I build/vulkan-headers-install/include \
//         mesa-bridge/test/vk_composite.c -L build/vulkan-loader-install/lib -lvulkan -o build/vk_composite
//     ./build/vk_composite [seconds] [fps]
//
// The program checks its own picture: over the overlay the pixels must be the blend of the desktop and the colour of the
// overlay, and away from it they must be the desktop. Exit status 0 when both hold.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <math.h>
#include <time.h>

#include "vk_overlay_vert_spv.h"
#include "vk_overlay_frag_spv.h"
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

// A display surface as a buffer the GPU can copy from or into: the bridge hands out the memory of the surface, and the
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

   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rn_vk_composite", .apiVersion = VK_API_VERSION_1_1};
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
   int (*present_fn)(uint32_t, int) = dlsym(lib, "rn_bridge_present");
   if (!present_fn) { fprintf(stderr, "rn_bridge_present not found\n"); return 2; }

   /* the surface of the system, and the two surfaces of the driver */
   uint32_t W = 0, H = 0, pitch = 0;
   void *sys = NULL, *ours[2] = {NULL, NULL};
   size_t sysLen = 0, ourLen = 0;
   if (scanout(0, &W, &H, &pitch, &sys, &sysLen)) { fprintf(stderr, "no display surface 0\n"); return 2; }
   for (int i = 0; i < 2; i++)
      if (scanout((uint32_t)(i + 1), &W, &H, &pitch, &ours[i], &ourLen)) { fprintf(stderr, "no display surface %d\n", i + 1); return 2; }
   printf("the desktop of the system: %ux%u, pitch %u bytes, %zu bytes\n", W, H, pitch, sysLen);

   PFN_vkGetMemoryHostPointerPropertiesEXT getHostProps = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(dev, "vkGetMemoryHostPointerPropertiesEXT");
   struct Buf bufSys, bufOurs[2];
   importSurface(dev, getHostProps, sys, sysLen, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &bufSys);
   for (int i = 0; i < 2; i++)
      importSurface(dev, getHostProps, ours[i], ourLen, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &bufOurs[i]);
   puts("the surface of the system and the two surfaces of the driver imported as buffers");

   /* the canvas: the picture of the system and the picture of the program, in one image the GPU renders into */
   const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
   VkImageCreateInfo imci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                             .extent = {W, H, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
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

   /* the render pass: the colour of the canvas is kept (the desktop is in it) and the overlay is blended over it */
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
                                   .pAttachments = &cview, .width = W, .height = H, .layers = 1};
   VkFramebuffer fb;
   CHECK(vkCreateFramebuffer(dev, &fbci, NULL, &fb));

   /* the pipeline: a square that turns, the matrix and the colour in a push constant */
   VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
   VkShaderModule vs, fs;
   smi.codeSize = vk_overlay_vert_spv_len; smi.pCode = (const uint32_t *)vk_overlay_vert_spv;
   CHECK(vkCreateShaderModule(dev, &smi, NULL, &vs));
   smi.codeSize = vk_overlay_frag_spv_len; smi.pCode = (const uint32_t *)vk_overlay_frag_spv;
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
   VkViewport vp = {0, 0, (float)W, (float)H, 0, 1};
   VkRect2D sc = {{0, 0}, {W, H}};
   VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc};
   VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
                                                .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   /* the overlay over the desktop: the colour of the overlay with its own alpha over the colour that is there */
   VkPipelineColorBlendAttachmentState cba = {.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
                                              .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
                                              .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
                                              .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba};
   VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages,
                                       .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
                                       .pMultisampleState = &ms, .pColorBlendState = &cb, .layout = pl, .renderPass = rp, .subpass = 0};
   VkPipeline pipe;
   CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, NULL, &pipe));

   /* the square: four corners and two triangles */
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

   /* the vertices and the indices are in the GPU once */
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

   /* the overlay: a square of a colour, half of it transparent, that turns in the middle of the screen */
   const float tint[4] = {0.20f, 0.85f, 1.0f, 0.55f};
   mat4 proj, view, mvp;
   m_persp(proj, 0.8f, (float)W / (float)H, 0.5f, 20.0f);
   m_trans(view, 0, 0, -5.5f);
   m_mul(mvp, proj, view);
   /* the square reaches 0.43 of the half height of the screen */
   const float halfPixels = 0.43f * (float)H * 0.5f;

   printf("composing the picture on the GPU: %d frames a second for %d s\n", fps, seconds);
   fflush(stdout);
   const double t0 = nowMs();
   const double period = 1000.0 / fps;
   int frames = 0, late = 0, flipsBad = 0;
   double copySum = 0, copyMax = 0, flipSum = 0, flipMax = 0;
   const int total = seconds * fps;
   for (int fr = 0; fr < total; fr++) {
      const int surf = (fr & 1) ? 2 : 1;                            /* the two surfaces of the driver in turn */
      const VkCommandBuffer c = cmd[fr & 1];
      CHECK(vkResetCommandBuffer(c, 0));
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
      CHECK(vkBeginCommandBuffer(c, &bi));

      /* 1. the picture of the system into the canvas */
      VkImageMemoryBarrier b1 = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                 .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                 .image = canvas, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);
      VkBufferImageCopy c1 = {.bufferOffset = 0, .bufferRowLength = pitch / 4, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .imageOffset = {0, 0, 0}, .imageExtent = {W, H, 1}};
      vkCmdCopyBufferToImage(c, bufSys.buf, canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c1);
      VkImageMemoryBarrier b2 = b1;
      b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b2.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
      b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b2.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b2);

      /* 2. the overlay over the picture of the system */
      struct PC { mat4 mvp; float tint[4]; float tint2[4]; } pc;
      memcpy(pc.mvp, mvp, sizeof(mvp));
      memcpy(pc.tint, tint, sizeof(tint));
      pc.tint2[0] = pc.tint2[1] = pc.tint2[2] = 0.0f;
      pc.tint2[3] = (float)fr / (float)fps * 0.9f;                /* the angle of the square */
      VkRenderPassBeginInfo rpbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb,
                                    .renderArea = {{0, 0}, {W, H}}, .clearValueCount = 0, .pClearValues = NULL};
      vkCmdBeginRenderPass(c, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
      VkDeviceSize voff = 0;
      vkCmdBindVertexBuffers(c, 0, 1, &vbuf, &voff);
      vkCmdBindIndexBuffer(c, ibuf, 0, VK_INDEX_TYPE_UINT16);
      vkCmdPushConstants(c, pl, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
      vkCmdDrawIndexed(c, 6, 1, 0, 0, 0);
      vkCmdEndRenderPass(c);

      /* 3. the canvas into the surface the display scans */
      VkBufferImageCopy c2 = {.bufferRowLength = pitch / 4, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .imageExtent = {W, H, 1}};
      vkCmdCopyImageToBuffer(c, canvas, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, bufOurs[surf - 1].buf, 1, &c2);
      VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(c));

      CHECK(vkResetFences(dev, 1, &fence[fr & 1]));
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c};
      const double s0 = nowMs();
      CHECK(vkQueueSubmit(q, 1, &si, fence[fr & 1]));
      CHECK(vkWaitForFences(dev, 1, &fence[fr & 1], VK_TRUE, 10000000000ull));
      const double s1 = nowMs();
      copySum += s1 - s0; if (s1 - s0 > copyMax) copyMax = s1 - s0;
      /* the display takes the surface at the next vertical update; the program does not wait for it */
      const double p0 = nowMs();
      const int pr = present_fn((uint32_t)surf, 0);
      const double pw = nowMs() - p0;
      flipSum += pw; if (pw > flipMax) flipMax = pw;
      if (pr) flipsBad++;
      frames++;
      const double target = t0 + (fr + 1) * period;
      if (nowMs() - target > period * 4) late++;
      while (nowMs() < target - 0.3) {
         struct timespec ts = {0, (long)((target - nowMs() > 1.0 ? target - nowMs() - 0.5 : 0.2) * 1e6)};
         nanosleep(&ts, NULL);
      }
   }
   const double elapsed = (nowMs() - t0) / 1000.0;
   printf("%d frames in %.2f s = %.2f fps; the wait for the copy of the picture %.2f ms on average, %.2f ms at the most; the flip %.2f ms on average, %.2f ms at the most; %d flips refused, %d frames late\n",
          frames, elapsed, frames / elapsed, copySum / frames, copyMax, flipSum / frames, flipMax, flipsBad, late);

   /* the picture on the surface: over the overlay the blend of the desktop and the colour of the overlay, away from it the desktop */
   const int surf = (frames & 1) ? 2 : 1;
   const volatile uint32_t *pic = (const volatile uint32_t *)ours[surf - 1];
   const volatile uint32_t *desk = (const volatile uint32_t *)sys;
   uint32_t inBad = 0, inN = 0, outBad = 0, outN = 0;
   const double cx = (double)W / 2.0, cy = (double)H / 2.0;
   for (uint32_t y = 0; y < H; y += 3) {
      for (uint32_t x = 0; x < W; x += 3) {
         const uint32_t p = pic[(size_t)y * (pitch / 4) + x] & 0x00ffffffu;
         const uint32_t d = desk[(size_t)y * (pitch / 4) + x] & 0x00ffffffu;
         const double dx = (double)x - cx, dy = (double)y - cy;
         const double dist = sqrt(dx * dx + dy * dy) / halfPixels;   /* 1 at the edge of the square */
         if (dist < 0.55) {                                         /* the middle of the square: the alpha is the one of the tint */
            inN++;
            for (int ch = 0; ch < 3; ch++) {
               const int sh = ch * 8;
               const double s = (double)((tint[2 - ch] * 255.0f) + 0.5f);   /* the channels of the tint, the blue one first */
               const double dd = (double)((d >> sh) & 0xff);
               const double want = s * tint[3] + dd * (1.0 - tint[3]);
               if (fabs((double)((p >> sh) & 0xff) - want) > 4.0) { inBad++; break; }
            }
         } else if (dist > 1.4) {                                  /* away from the square: the picture of the system */
            outN++;
            if (p != d) outBad++;
         }
      }
   }
   printf("over the overlay: %u of %u sampled pixels are not the blend of the desktop and the colour of the overlay\n", inBad, inN);
   printf("away from the overlay: %u of %u sampled pixels are not the picture of the system\n", outBad, outN);
   present_fn(0, 1);                                               /* give the screen back to the desktop of the system */
   puts("the display scans the surface of the system again");
   const int ok = inN > 1000 && outN > 1000 && inBad * 100 <= inN * 2 && outBad * 100 <= outN * 2 && !flipsBad && !late;
   puts(ok ? "PASS" : "FAIL");
   return ok ? 0 : 1;
}
