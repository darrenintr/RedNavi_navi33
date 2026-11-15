// The desktop of the system, copied by the GPU into the surface the display scans out (checkpoint 0.0.109).
//
// The display of this card can be pointed at a surface of the driver (the takeover of checkpoint 0.0.106). The system
// then paints its picture into a surface nobody reads, and the picture of the desktop has to be carried over, every
// frame, or the screen shows what the program drew and nothing else.
//
// This program does that copy with the GPU: a copy of the whole surface from the surface of the system into one of the
// surfaces of the driver, then a page flip to that surface. The two surfaces of the driver are used in turn, so the copy
// always runs into the surface the display is not scanning.
//
//     clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -I build/vulkan-headers-install/include \
//         mesa-bridge/test/vk_desktop.c -L build/vulkan-loader-install/lib -lvulkan -o build/vk_desktop
//     ./build/vk_desktop [seconds]
//
// Exit status 0 when the copy ran, the display took the surfaces of the driver and the picture in them is the picture of
// the system.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <time.h>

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

// A checksum of a picture, so that two of them can be told apart. Every fourth dword: the picture is 8 MB and the
// window the CPU reaches is write-combined.
static uint64_t pictureSum(const void *p, size_t bytes)
{
   const volatile uint32_t *w = (const volatile uint32_t *)p;
   uint64_t h = 1469598103934665603ull;
   for (size_t i = 0; i + 4 <= bytes; i += 16) {
      h ^= (uint64_t)w[i / 4];
      h *= 1099511628211ull;
   }
   return h;
}

// How much of one picture is not in the other. The copy of the picture of the system is at most one frame behind, so the
// pixels the system drew in that frame are the ones that differ: the copy is right when almost nothing differs.
static uint32_t pictureDiff(const void *a, const void *b, size_t bytes, uint32_t *sampled)
{
   const volatile uint32_t *x = (const volatile uint32_t *)a, *y = (const volatile uint32_t *)b;
   uint32_t diff = 0, n = 0;
   for (size_t i = 0; i + 4 <= bytes; i += 16) {
      n++;
      if (x[i / 4] != y[i / 4]) diff++;
   }
   *sampled = n;
   return diff;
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
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rn_vk_desktop", .apiVersion = VK_API_VERSION_1_1};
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

   VkCommandPool pool;
   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = (uint32_t)fam};
   CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
   VkCommandBuffer cmd[2];
   VkCommandBufferAllocateInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   for (int i = 0; i < 2; i++) CHECK(vkAllocateCommandBuffers(dev, &cbi, &cmd[i]));
   VkFence fence;
   VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   CHECK(vkCreateFence(dev, &fci, NULL, &fence));

   const uint64_t sumBefore = pictureSum(sys, sysLen);
   const double t0 = nowMs();
   const int fps = 60;
   const double period = 1000.0 / fps;
   int frames = 0, late = 0, flipsBad = 0;
   double flipSum = 0, flipMax = 0;
   while (nowMs() - t0 < seconds * 1000.0) {
      const int surf = (frames & 1) ? 2 : 1;                         /* the two surfaces of the driver in turn */
      /* the copy of the picture of the system into the surface the display is not scanning */
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
      CHECK(vkBeginCommandBuffer(cmd[surf - 1], &bi));
      const VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = sysLen};
      vkCmdCopyBuffer(cmd[surf - 1], bufSys.buf, bufOurs[surf - 1].buf, 1, &region);
      CHECK(vkEndCommandBuffer(cmd[surf - 1]));
      CHECK(vkResetFences(dev, 1, &fence));
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd[surf - 1]};
      CHECK(vkQueueSubmit(q, 1, &si, fence));
      CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 10000000000ull));
      const double p0 = nowMs();
      const int pr = present_fn((uint32_t)surf, 1);
      const double pw = nowMs() - p0;
      flipSum += pw; if (pw > flipMax) flipMax = pw;
      if (pr) flipsBad++;
      frames++;
      const double target = t0 + frames * period;
      if (nowMs() - target > period * 4) late++;
      while (nowMs() < target - 0.3) {                              /* pace the loop */
         struct timespec ts = {0, (long)((target - nowMs() > 1.0 ? target - nowMs() - 0.5 : 0.2) * 1e6)};
         nanosleep(&ts, NULL);
      }
   }
   const double elapsed = (nowMs() - t0) / 1000.0;
   printf("%d frames in %.2f s = %.2f fps; the wait for the flip %.2f ms on average, %.2f ms at the most, %d flips not done within 50 ms\n",
          frames, elapsed, frames / elapsed, flipSum / frames, flipMax, flipsBad);
   const uint64_t sysSum = pictureSum(sys, sysLen);
   uint32_t sampled = 0;
   const uint32_t diff = pictureDiff(sys, ours[0], ourLen, &sampled);
   printf("the picture of the system: 0x%016llx before, 0x%016llx now; it changed while the program ran: %s\n",
          (unsigned long long)sumBefore, (unsigned long long)sysSum, sysSum != sumBefore ? "yes" : "no");
   printf("the picture in the surface of the display: %u of %u sampled pixels are not the picture of the system (%.3f%%)\n",
          diff, sampled, sampled ? 100.0 * diff / sampled : 0.0);
   present_fn(0, 1);                                                /* give the screen back to the desktop of the system */
   puts("the display scans the surface of the system again");
   const int ok = !flipsBad && !late && sampled && diff * 100 <= sampled * 2;
   puts(ok ? "PASS" : "FAIL");
   return ok ? 0 : 1;
}
