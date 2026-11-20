// Dumps the display surfaces of the card to a BMP file, so that what the card
// scans out can be compared with what the system captures (screencapture).
//
// The surfaces are the ones the user client hands out as RN_BO_SCANOUT: the
// surface the system draws into and the further surfaces of the same size.
// The memory is mapped write-combined, so the read is slow but harmless.
//
//     clang -O1 -Wall -arch x86_64 -mmacosx-version-min=12 -framework IOKit tools/rn_scanout_dump.c -o build/rn_scanout_dump
//     ./build/rn_scanout_dump /tmp/scanout            # writes /tmp/scanout-0.bmp, /tmp/scanout-1.bmp
//
// The user client is open to every process when the card was booted with
// rednavi_uc_anyone=1; otherwise the program needs administrator privilege.
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../RedNavi/rn_uapi.h"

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
    *bytes = len < out.size ? len : out.size;
    return 0;
}

// A 24-bit BMP, the bottom-up form that every reader takes.
static int writeBmp(const char *path, const uint8_t *pixels, uint32_t width, uint32_t height, uint32_t pitch) {
    const uint32_t rowBytes = width * 3;
    const uint32_t pad = (4 - (rowBytes & 3)) & 3;
    const uint32_t stride = rowBytes + pad;
    const uint32_t dataBytes = stride * height;
    const uint32_t headerBytes = 14 + 40;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint8_t header[54] = {0};
    header[0] = 'B'; header[1] = 'M';
    const uint32_t fileBytes = headerBytes + dataBytes;
    memcpy(header + 2, &fileBytes, 4);
    const uint32_t dataOffset = headerBytes;
    memcpy(header + 10, &dataOffset, 4);
    const uint32_t dibSize = 40;
    memcpy(header + 14, &dibSize, 4);
    const int32_t w = (int32_t)width, h = (int32_t)height;
    memcpy(header + 18, &w, 4);
    memcpy(header + 22, &h, 4);
    const uint16_t planes = 1, bits = 24;
    memcpy(header + 26, &planes, 2);
    memcpy(header + 28, &bits, 2);
    const uint32_t compression = 0;
    memcpy(header + 30, &compression, 4);
    memcpy(header + 34, &dataBytes, 4);
    fwrite(header, 1, sizeof header, f);
    uint8_t *row = calloc(1, stride);
    if (!row) { fclose(f); return -1; }
    int ok = !ferror(f);
    for (int32_t y = (int32_t)height - 1; y >= 0; y--) {
        const uint8_t *src = pixels + (size_t)y * pitch;
        for (uint32_t x = 0; x < width; x++) {
            // Little-endian XRGB8888 and the BMP row both store B, G, R.
            memcpy(row + x * 3, src + x * 4, 3);
        }
        if (fwrite(row, 1, stride, f) != stride) { ok = 0; break; }
    }
    free(row);
    if (fclose(f)) ok = 0;
    return ok ? 0 : -1;
}

int main(int argc, char **argv) {
    const char *prefix = argc > 1 ? argv[1] : "/tmp/scanout";
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) { fprintf(stderr, "no RedNaviProbe\n"); return 1; }
    io_connect_t c;
    if (IOServiceOpen(svc, mach_task_self(), 0, &c) != KERN_SUCCESS) {
        fprintf(stderr, "cannot open the probe (it needs administrator privilege unless rednavi_uc_anyone=1)\n");
        IOObjectRelease(svc);
        return 1;
    }
    IOObjectRelease(svc);

    struct rn_uc_info info;
    size_t infoSize = sizeof(info);
    if (IOConnectCallStructMethod(c, RN_UC_INFO, NULL, 0, &info, &infoSize) != KERN_SUCCESS) {
        fprintf(stderr, "no info\n");
        return 1;
    }
    if (!info.fb_width || !info.fb_height || !info.fb_pitch) {
        fprintf(stderr, "the card has no display surface (%ux%u pitch %u)\n", info.fb_width, info.fb_height, info.fb_pitch);
        return 1;
    }
    printf("display surface: %ux%u, pitch %u bytes, %u surfaces\n", info.fb_width, info.fb_height, info.fb_pitch, info.fb_surfaces);

    int failed = 0;
    for (uint32_t i = 0; i < (info.fb_surfaces ? info.fb_surfaces : 1); i++) {
        void *cpu = NULL;
        uint64_t bytes = 0;
        if (mapSurface(c, i, &cpu, &bytes) || bytes < (uint64_t)info.fb_pitch * info.fb_height ||
            info.fb_pitch < (uint64_t)info.fb_width * 4) {
            fprintf(stderr, "cannot map all pixels of surface %u\n", i);
            failed = 1;
            continue;
        }
        char path[512];
        snprintf(path, sizeof path, "%s-%u.bmp", prefix, i);
        const int ok = writeBmp(path, cpu, info.fb_width, info.fb_height, info.fb_pitch) == 0;
        printf("surface %u: %llu bytes -> %s (%s)\n", i, (unsigned long long)bytes, path, ok ? "written" : "failed");
        failed |= !ok;
    }
    IOServiceClose(c);
    return failed;
}
