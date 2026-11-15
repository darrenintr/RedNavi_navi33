/* A read-only look at what RADV offers on this card: the physical device, its queue families, its memory heaps and a few limits. It creates no device, submits no work and leaves the queue alone.
 */
#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

int main(void)
{
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "rn_vk_probe", .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance inst;
   VkResult r = vkCreateInstance(&ici, NULL, &inst);
   if (r != VK_SUCCESS) {
      fprintf(stderr, "vkCreateInstance = %d\n", (int)r);
      return 2;
   }
   uint32_t n = 0;
   r = vkEnumeratePhysicalDevices(inst, &n, NULL);
   printf("physical devices: %u (r %d)\n", n, (int)r);
   if (!n)
      return 2;
   VkPhysicalDevice pd;
   n = 1;
   r = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (r != VK_SUCCESS) {
      fprintf(stderr, "vkEnumeratePhysicalDevices = %d\n", (int)r);
      return 2;
   }
   VkPhysicalDeviceProperties p;
   vkGetPhysicalDeviceProperties(pd, &p);
   printf("device: %s\n", p.deviceName);
   printf("api %u.%u.%u  driver %u  vendor 0x%x  device 0x%x  type %u\n", VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
          VK_VERSION_PATCH(p.apiVersion), p.driverVersion, p.vendorID, p.deviceID, p.deviceType);
   uint32_t nq = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, NULL);
   if (nq > 8)
      nq = 8;
   VkQueueFamilyProperties qf[8];
   vkGetPhysicalDeviceQueueFamilyProperties(pd, &nq, qf);
   printf("queue families: %u\n", nq);
   for (uint32_t i = 0; i < nq; i++)
      printf("  family %u: flags 0x%x  graphics %d compute %d transfer %d  queues %u  timestamp bits %u\n", i, qf[i].queueFlags,
             !!(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT), !!(qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT),
             !!(qf[i].queueFlags & VK_QUEUE_TRANSFER_BIT), qf[i].queueCount, qf[i].timestampValidBits);
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
      printf("  heap %u: %llu bytes  flags 0x%x\n", i, (unsigned long long)mp.memoryHeaps[i].size, mp.memoryHeaps[i].flags);
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      printf("  type %u: heap %u  flags 0x%x\n", i, mp.memoryTypes[i].heapIndex, mp.memoryTypes[i].propertyFlags);
   printf("limits: maxImageDimension2D %u  maxFramebufferWidth %u  maxColorAttachments %u  timestampPeriod %f\n", p.limits.maxImageDimension2D,
          p.limits.maxFramebufferWidth, p.limits.maxColorAttachments, p.limits.timestampPeriod);
   vkDestroyInstance(inst, NULL);
   return 0;
}
