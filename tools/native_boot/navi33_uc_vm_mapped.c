// SPDX-License-Identifier: BSD-3-Clause
// The pages a connection has mapped (checkpoint 0.0.101).
//
// The property navi33-vm published the number of the pages a connection had
// mapped since it started, not the number it has mapped now: the count went
// up when a mapping was made and never came down, not when a mapping was
// unmapped and not when the connection gave its VMID back. A program that
// wanted to know what its address space holds had to count it itself.
//
// The program opens the user client (which takes a VMID of its own), maps
// two buffers of device-local VRAM, unmaps them one after the other, and
// checks the count of the property after every step. Then it maps one more
// and closes the connection: the count has to be zero, because the VMID went
// back to the pool with its tree.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_vm_mapped.c -o build/navi33_uc_vm_mapped
//     ./build/navi33_uc_vm_mapped
//
// The program ends with 0 when the count followed the mappings, and with 1
// when it did not.
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../RedNavi/rn_uapi.h"

#define BIG_SIZE   (16ull << 20)      // 4096 pages
#define SMALL_SIZE (4ull << 20)       // 1024 pages
#define VA_A       0x10000ull         // the first address of the window
#define VA_B       0x2000000ull       // after the 16 MB of the first one
#define VA_C       0x3000000ull       // after the 4 MB of the second one

static io_connect_t gConn;

static int openClient(void)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) { printf("no RedNaviProbe service\n"); return 0; }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &gConn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) { printf("IOServiceOpen: 0x%x (administrator, or boot-arg rednavi_uc_anyone=1)\n", kr); return 0; }
    return 1;
}

// The count of the pages the connection has mapped.
static int readMapped(uint32_t *mapped, uint32_t *vmid)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) return 0;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("navi33-vm"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return 0;
    int ok = 0;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFDictionaryRef d = (CFDictionaryRef)prop;
        CFNumberRef m = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("mapped"));
        CFNumberRef v = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("vmid"));
        if (m && v) {
            int64_t mv = 0, vv = 0;
            CFNumberGetValue(m, kCFNumberSInt64Type, &mv);
            CFNumberGetValue(v, kCFNumberSInt64Type, &vv);
            *mapped = (uint32_t)mv;
            *vmid = (uint32_t)vv;
            ok = 1;
        }
    }
    CFRelease(prop);
    return ok;
}

static int makeBuffer(uint64_t size, uint32_t *handle)
{
    struct rn_uc_bo_create in = {size, RN_BO_VRAM, 0};
    struct rn_uc_bo_info bo;
    size_t boSize = sizeof(bo);
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize);
    if (kr != KERN_SUCCESS) return 0;
    *handle = bo.handle;
    return 1;
}

static kern_return_t mapBuffer(uint32_t handle, uint64_t va, uint64_t size)
{
    struct rn_uc_va_map map = {handle, 0, va, 0, size};
    return IOConnectCallStructMethod(gConn, RN_UC_VA_MAP, &map, sizeof(map), NULL, NULL);
}

static int unmapBuffer(uint64_t va, uint64_t size)
{
    struct rn_uc_va_unmap unmap = {va, size};
    return IOConnectCallStructMethod(gConn, RN_UC_VA_UNMAP, &unmap, sizeof(unmap), NULL, NULL) == KERN_SUCCESS;
}

int main(void)
{
    if (!openClient())
        return 1;

    uint32_t mapped = 0, vmid = 0;
    if (!readMapped(&mapped, &vmid)) {
        printf("no navi33-vm property\n");
        return 1;
    }
    // A connection that has just started has the page of its fence in its
    // tree (checkpoint 0.0.90), so the count starts at one and not at zero.
    const uint32_t base = mapped;
    printf("the connection has VMID %u and %u pages mapped (the page of its fence)\n", vmid, base);
    if (vmid == 0) {
        printf("the connection did not get a VMID\n");
        return 1;
    }

    uint32_t handleA = 0, handleB = 0;
    if (!makeBuffer(BIG_SIZE, &handleA) || !makeBuffer(SMALL_SIZE, &handleB)) {
        printf("the buffers were refused\n");
        return 1;
    }
    kern_return_t kr = mapBuffer(handleA, VA_A, BIG_SIZE);
    printf("the mapping of the first buffer: 0x%x\n", kr);
    if (kr != KERN_SUCCESS) {
        printf("the mapping was refused\n");
        return 1;
    }
    kr = mapBuffer(handleB, VA_B, SMALL_SIZE);
    printf("the mapping of the second buffer: 0x%x\n", kr);
    if (kr != KERN_SUCCESS) {
        printf("the mapping was refused\n");
        return 1;
    }
    readMapped(&mapped, &vmid);
    printf("two mappings (4096 and 1024 pages): %u pages mapped\n", mapped);
    if (mapped != base + 4096 + 1024) {
        printf("the count does not follow the mappings\n");
        return 1;
    }

    if (!unmapBuffer(VA_A, BIG_SIZE)) {
        printf("the unmapping was refused\n");
        return 1;
    }
    readMapped(&mapped, &vmid);
    printf("after the unmapping of the first one: %u pages mapped\n", mapped);
    if (mapped != base + 1024) {
        printf("the count did not go down\n");
        return 1;
    }

    if (!unmapBuffer(VA_B, SMALL_SIZE)) {
        printf("the second unmapping was refused\n");
        return 1;
    }
    readMapped(&mapped, &vmid);
    printf("after the unmapping of the second one: %u pages mapped\n", mapped);
    if (mapped != base) {
        printf("the count did not go back to what it was\n");
        return 1;
    }

    // The connection gives its VMID back with the mapping still in it: the
    // count has to be zero afterwards.
    kr = mapBuffer(handleA, VA_C, BIG_SIZE);
    printf("the mapping of the third buffer: 0x%x\n", kr);
    if (kr != KERN_SUCCESS) {
        printf("the mapping was refused\n");
        return 1;
    }
    readMapped(&mapped, &vmid);
    printf("one mapping again: %u pages mapped\n", mapped);
    if (mapped != base + 4096) {
        printf("the count does not follow the mappings\n");
        return 1;
    }
    IOServiceClose(gConn);
    readMapped(&mapped, &vmid);
    printf("after the connection is closed: %u pages mapped\n", mapped);
    if (mapped != 0) {
        printf("the count of a connection that is gone is not zero\n");
        return 1;
    }

    printf("PASS: the count says what the connection has mapped now\n");
    return 0;
}
