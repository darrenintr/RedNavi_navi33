// Puts the picture the system draws into the surface the display scans out now into a surface of the driver, so
// that the screen shows the desktop again when the display was taken over (checkpoint 0.0.107).
//
// The display of this card was pointed at a surface of the driver, and the system keeps drawing its own picture into
// the surface it knows, which nobody scans any more. This copies that picture over, so that the screen shows the
// desktop of the system again.
//
//     clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -framework IOKit tools/rn_mirror.c -o build/rn_mirror
//     ./build/rn_mirror [surface to copy from, default 0] [surface to copy into, default 1]
//
// The user client is open to every process when the card was booted with rednavi_uc_anyone=1.
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../RedNavi/rn_uapi.h"

// The memory of a display surface, mapped into this process: write-combined, the window the CPU reaches.
static int mapSurface(io_connect_t c, uint32_t surface, void **cpu, uint64_t *bytes) {
    struct rn_uc_bo_create in = {0, RN_BO_SCANOUT, surface};
    struct rn_uc_bo_info out;
    size_t outSize = sizeof(out);
    if (IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &in, sizeof(in), &out, &outSize) != KERN_SUCCESS)
        return -1;
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    if (IOConnectMapMemory64(c, out.handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS)
        return -1;
    *cpu = (void *)(uintptr_t)addr;
    *bytes = out.size;
    return 0;
}

int main(int argc, char **argv) {
    const uint32_t from = argc > 1 ? (uint32_t)atoi(argv[1]) : 0u;
    const uint32_t into = argc > 2 ? (uint32_t)atoi(argv[2]) : 1u;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) { fprintf(stderr, "no RedNaviProbe\n"); return 1; }
    io_connect_t c;
    if (IOServiceOpen(svc, mach_task_self(), 0, &c) != KERN_SUCCESS) { fprintf(stderr, "cannot open the probe\n"); IOObjectRelease(svc); return 1; }
    IOObjectRelease(svc);

    struct rn_uc_info info;
    size_t infoSize = sizeof(info);
    if (IOConnectCallStructMethod(c, RN_UC_INFO, NULL, 0, &info, &infoSize) != KERN_SUCCESS) { fprintf(stderr, "no info\n"); return 1; }
    printf("display surface: %ux%u, pitch %u bytes, %u surfaces\n", info.fb_width, info.fb_height, info.fb_pitch, info.fb_surfaces);

    void *src = NULL, *dst = NULL;
    uint64_t srcBytes = 0, dstBytes = 0;
    if (mapSurface(c, from, &src, &srcBytes) || mapSurface(c, into, &dst, &dstBytes)) {
        fprintf(stderr, "cannot map the surfaces\n");
        return 1;
    }
    const uint64_t n = srcBytes < dstBytes ? srcBytes : dstBytes;
    printf("copying %llu bytes from surface %u into surface %u\n", (unsigned long long)n, from, into);
    memcpy(dst, src, (size_t)n);
    printf("done\n");
    return 0;
}
