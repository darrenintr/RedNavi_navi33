// Runs the Vulkan layer under the Metal plug-in (RedNaviMTL/rn_vk.c) in a plain process, without Metal and without the accelerator kext.
//
// The plug-in itself cannot be exercised without the accelerator kext and the Metal runtime, so on a machine where the accelerator
// cannot be deployed this is how the layer under it is checked: it opens RADV by hand and talks to the card through the user client of
// the probe, and the check is the same one the plug-in's own test runs (RedNaviMTL/rn_vk_selftest.c): one compute dispatch, every value
// checked.
//
//   clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -I build/vulkan-headers-install/include -I RedNaviMTL -I mesa-bridge/test \
//       tools/rn_mtl_selftest.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c -framework IOSurface -framework CoreFoundation -o build/rn_mtl_selftest
//   RN_VK_DIR=<the directory with libvulkan_radeon.dylib> ./build/rn_mtl_selftest
//
// The directory is the one $RN_VK_DIR names, else the one the plug-in would use on its own (/Library/Application Support/RedNavi/vk).
// Exit status 0 when every value the compute kernel wrote came back right.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <stdio.h>
#include <string.h>
#include "rn_vk.h"

enum { surface_width = 1024, surface_height = 4, row_pitch = 4352, allocation_bytes = 20480 };

static IOSurfaceRef make_surface(void)
{
   static const int32_t values[] = {surface_width, surface_height, 4, row_pitch, 0x42475241, allocation_bytes};
   const CFStringRef keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                               kIOSurfaceBytesPerRow, kIOSurfacePixelFormat, kIOSurfaceAllocSize};
   CFMutableDictionaryRef properties = CFDictionaryCreateMutable(kCFAllocatorDefault, 6,
      &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
   if (!properties) return NULL;
   for (unsigned i = 0; i < sizeof(values) / sizeof(*values); i++) {
      CFNumberRef value = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &values[i]);
      if (!value) { CFRelease(properties); return NULL; }
      CFDictionarySetValue(properties, keys[i], value);
      CFRelease(value);
   }
   IOSurfaceRef surface = IOSurfaceCreate(properties);
   CFRelease(properties);
   return surface;
}

static int test_iosurface_dma(const char *dir)
{
   char error[200] = "";
   rn_vk *vk = rn_vk_open(dir, error, sizeof(error));
   if (!vk) { fprintf(stderr, "rn_vk_open failed: %s\n", error); return 1; }
   IOSurfaceRef surface = make_surface();
   uint8_t *base = surface ? IOSurfaceGetBaseAddress(surface) : NULL;
   if (!base || ((uintptr_t)base & 4095) || IOSurfaceGetBytesPerRow(surface) != row_pitch ||
       IOSurfaceGetAllocSize(surface) < allocation_bytes) {
      fprintf(stderr, "The padded IOSurface could not be allocated.\n");
      if (surface) CFRelease(surface);
      rn_vk_close(vk);
      return 1;
   }
   rn_vk_image *image = rn_vk_image_create_surface(vk, RN_VK_BGRA8, surface_width, surface_height, IOSurfaceGetID(surface));
   rn_vk_buffer *source = NULL;
   unsigned copies = 0;
   const uint32_t seed = IOSurfaceGetSeed(surface);
   for (unsigned frame = 0; image && frame < 4; frame++) {
      const uint32_t pattern = 0xff000000u | (frame << 16);
      for (unsigned y = 0; y < surface_height; y++) {
         uint32_t *row = (uint32_t *)(base + y * row_pitch);
         for (unsigned x = 0; x < row_pitch / sizeof(*row); x++)
            row[x] = x < surface_width ? pattern | (y << 12) | x : 0xdeadbeefu;
      }
      if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) break;
      if (!source) source = rn_vk_import_read_only_host(vk, base, allocation_bytes);
      const int uploaded = source && rn_vk_surface_copy_from_host(vk, image, source, row_pitch) == 1;
      const int unlocked = IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
      if (!uploaded || !unlocked || IOSurfaceGetSeed(surface) != seed || !rn_vk_image_sync_to_host(vk, image)) break;
      const uint32_t *seen = rn_vk_image_staging(image);
      int passed = seen != NULL;
      for (unsigned y = 0; passed && y < surface_height; y++)
         passed = memcmp(seen + y * surface_width, base + y * row_pitch, surface_width * sizeof(*seen)) == 0;
      if (!passed) break;
      copies++;
   }
   rn_vk_buffer_destroy(vk, source);
   rn_vk_image_destroy(vk, image);
   CFRelease(surface);
   rn_vk_close(vk);
   fprintf(stderr, "IOSurface DMA: %u/4 GPU copies with correct pixels\n", copies);
   return copies == 4 ? 0 : 1;
}

int main(int argc, char **argv)
{
   if (argc > 1 && strcmp(argv[1], "--iosurface-dma") == 0)
      return test_iosurface_dma(argc > 2 ? argv[2] : NULL);
   return rn_vk_selftest(argc > 1 ? argv[1] : NULL);
}
