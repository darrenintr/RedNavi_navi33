// Runs the Vulkan layer under the Metal plug-in (RedNaviMTL/rn_vk.c) in a plain process, without Metal and without the accelerator kext.
//
// The plug-in itself cannot be exercised without the accelerator kext and the Metal runtime, so on a machine where the accelerator
// cannot be deployed this is how the layer under it is checked: it opens RADV by hand and talks to the card through the user client of
// the probe, and the check is the same one the plug-in's own test runs (RedNaviMTL/rn_vk_selftest.c): one compute dispatch, every value
// checked.
//
//   clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -I build/vulkan-headers-install/include -I RedNaviMTL -I mesa-bridge/test \
//       tools/rn_mtl_selftest.c RedNaviMTL/rn_vk.c RedNaviMTL/rn_vk_selftest.c -o build/rn_mtl_selftest
//   RN_VK_DIR=<the directory with libvulkan_radeon.dylib> ./build/rn_mtl_selftest
//
// The directory is the one $RN_VK_DIR names, else the one the plug-in would use on its own (/Library/Application Support/RedNavi/vk).
// Exit status 0 when every value the compute kernel wrote came back right.
#include <stdio.h>

int rn_vk_selftest(const char *dir);

int main(int argc, char **argv)
{
   return rn_vk_selftest(argc > 1 ? argv[1] : NULL);
}
