#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../RedNavi/rn_uapi.h"

// Writes a pattern into one of the scanout surfaces of the card, so that the
// capture path can be asked what it reads: if the picture of the capture
// changes, the capture reads that buffer.
//
//     clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -framework IOKit tools/rn_surface_tag.c -o build/rn_surface_tag
//     ./build/rn_surface_tag <surface> <x> <y> <w> <h>
int main(int argc, char **argv) {
    uint32_t surface = argc > 1 ? (uint32_t)atoi(argv[1]) : 0;
    uint32_t x0 = argc > 2 ? (uint32_t)atoi(argv[2]) : 0;
    uint32_t y0 = argc > 3 ? (uint32_t)atoi(argv[3]) : 0;
    uint32_t w = argc > 4 ? (uint32_t)atoi(argv[4]) : 256;
    uint32_t h = argc > 5 ? (uint32_t)atoi(argv[5]) : 256;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) { fprintf(stderr, "no RedNaviProbe\n"); return 1; }
    io_connect_t c;
    if (IOServiceOpen(svc, mach_task_self(), 0, &c) != KERN_SUCCESS) {
        fprintf(stderr, "cannot open the probe\n"); IOObjectRelease(svc); return 1;
    }
    IOObjectRelease(svc);
    struct rn_uc_info info;
    size_t infoSize = sizeof(info);
    if (IOConnectCallStructMethod(c, RN_UC_INFO, NULL, 0, &info, &infoSize) != KERN_SUCCESS) {
        fprintf(stderr, "no info\n"); IOServiceClose(c); return 1;
    }
    const uint32_t pitch = info.fb_pitch;
    printf("display %ux%u pitch %u, %u surfaces\n", info.fb_width, info.fb_height, pitch, info.fb_surfaces);
    if (!pitch) { fprintf(stderr, "no pitch\n"); IOServiceClose(c); return 1; }
    struct rn_uc_bo_create in = {0, RN_BO_SCANOUT, surface};
    struct rn_uc_bo_info out;
    size_t outSize = sizeof(out);
    if (IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &in, sizeof(in), &out, &outSize) != KERN_SUCCESS) {
        fprintf(stderr, "cannot create the scanout bo of surface %u\n", surface); IOServiceClose(c); return 1;
    }
    mach_vm_address_t addr = 0; mach_vm_size_t len = 0;
    if (IOConnectMapMemory64(c, out.handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS) {
        fprintf(stderr, "cannot map surface %u\n", surface); IOServiceClose(c); return 1;
    }
    uint8_t *px = (uint8_t *)(uintptr_t)addr;
    printf("surface %u mapped at %p, %llu bytes, bo size %llu\n", surface, px, (unsigned long long)len, (unsigned long long)out.size);
    const uint64_t need = ((uint64_t)(y0 + h) * pitch) + (uint64_t)(x0 + w) * 4;
    if (len < need) {
        fprintf(stderr, "the mapping is %llu bytes, the pattern needs %llu: not written\n", (unsigned long long)len, (unsigned long long)need);
        IOServiceClose(c);
        return 1;
    }
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = px + (size_t)(y0 + y) * pitch + (size_t)x0 * 4;
        for (uint32_t x = 0; x < w; x++) {
            uint32_t v = ((x / 16 + y / 16) & 1) ? 0x00ff00ffu : 0x0000ff00u;  // magenta and green blocks
            memcpy(row + (size_t)x * 4, &v, 4);
        }
    }
    uint32_t check = 0; memcpy(&check, px + (size_t)y0 * pitch + (size_t)x0 * 4, 4);
    printf("wrote %ux%u at %u %u of surface %u; first pixel now %08x\n", w, h, x0, y0, surface, check);
    IOServiceClose(c);
    return 0;
}
