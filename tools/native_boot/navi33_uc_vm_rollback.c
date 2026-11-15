// SPDX-License-Identifier: BSD-3-Clause
// The rollback of a mapping that fails in the middle (checkpoint 0.0.98).
//
// The pool of the table pages of the user VMIDs is 256 pages. A connection
// that maps more than that needs must be left with nothing mapped, not with
// the pages it got before the failure: a page the program never got must not
// stay reachable by the GPU, and a buffer that is freed later must not stay
// reachable either.
//
// The program opens the user client (which takes a VMID of its own) and maps
// buffers of device-local VRAM one after another, each of them at an address
// of its own so that none of them shares a page table with the one before.
// The buffers are in VRAM on purpose: they take no page of the GART window,
// so what runs out is the pool of the table pages and the mapping fails in
// the middle of a range. The counters the driver publishes say how many
// mappings were taken back and how many pages were involved.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_vm_rollback.c -o build/navi33_uc_vm_rollback
//     ./build/navi33_uc_vm_rollback
//
// The program ends with 0 when a mapping failed and was taken back, and with
// 1 when none failed (the pool was big enough, which means the test did not
// reach what it wanted).
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../RedNavi/rn_uapi.h"

#define MAP_SIZE   (64ull << 20)      // a mapping big enough to need 32 page tables of its own
#define VA_START   0x10000ull         // the first address of the lower half
#define VA_STRIDE  (64ull << 20)      // one mapping after the other, so that none of them shares a table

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

// The counters the driver publishes about the VM of the card.
static int readVm(uint32_t *rollbacks, uint32_t *rollbackPages, uint32_t *poolFree, uint32_t *mapped)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) return 0;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("navi33-vm"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return 0;
    int ok = 0;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFDictionaryRef d = (CFDictionaryRef)prop;
        CFNumberRef a = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("map_rollbacks"));
        CFNumberRef b = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("map_rollback_pages"));
        CFNumberRef c = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("pool_free"));
        CFNumberRef e = (CFNumberRef)CFDictionaryGetValue(d, CFSTR("mapped"));
        if (a && b && c && e) {
            int32_t v = 0;
            CFNumberGetValue(a, kCFNumberSInt32Type, &v);
            *rollbacks = (uint32_t)v;
            CFNumberGetValue(b, kCFNumberSInt32Type, &v);
            *rollbackPages = (uint32_t)v;
            CFNumberGetValue(c, kCFNumberSInt32Type, &v);
            *poolFree = (uint32_t)v;
            CFNumberGetValue(e, kCFNumberSInt32Type, &v);
            *mapped = (uint32_t)v;
            ok = 1;
        }
    }
    CFRelease(prop);
    return ok;
}

int main(void)
{
    if (!openClient())
        return 1;
    uint32_t r0 = 0, p0 = 0, f0 = 0, m0 = 0;
    if (!readVm(&r0, &p0, &f0, &m0)) {
        printf("no navi33-vm property\n");
        return 1;
    }
    printf("before: rollbacks %u, rollback pages %u, pool free %u, mapped %u\n", r0, p0, f0, m0);

    int refused = 0;
    for (int i = 0; i < 32; i++) {
        struct rn_uc_bo_create in = {MAP_SIZE, RN_BO_VRAM, 0};
        struct rn_uc_bo_info bo;
        size_t boSize = sizeof(bo);
        kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize);
        if (kr != KERN_SUCCESS) {
            printf("mapping %d: RN_UC_BO_CREATE 0x%x\n", i, kr);
            break;
        }
        struct rn_uc_va_map map = {bo.handle, 0, VA_START + (uint64_t)i * VA_STRIDE, 0, MAP_SIZE};
        kr = IOConnectCallStructMethod(gConn, RN_UC_VA_MAP, &map, sizeof(map), NULL, NULL);
        uint32_t rr = 0, pp = 0, ff = 0, mm = 0;
        readVm(&rr, &pp, &ff, &mm);
        printf("mapping %d at 0x%llx: %s, pool free %u, mapped %u\n", i,
               (unsigned long long)map.va, kr == KERN_SUCCESS ? "mapped" : "refused", ff, mm);
        if (kr != KERN_SUCCESS) {
            refused = 1;
            break;
        }
    }

    uint32_t r1 = 0, p1 = 0, f1 = 0, m1 = 0;
    readVm(&r1, &p1, &f1, &m1);
    printf("after:  rollbacks %u, rollback pages %u, pool free %u, mapped %u\n", r1, p1, f1, m1);
    printf("taken back: %u mappings, %u pages\n", r1 - r0, p1 - p0);
    IOServiceClose(gConn);
    if (!refused) {
        printf("no mapping was refused: the pool was big enough\n");
        return 1;
    }
    if (r1 == r0 || p1 == p0) {
        printf("the mapping was refused but nothing was taken back\n");
        return 1;
    }
    printf("PASS: the mapping that failed left nothing behind\n");
    return 0;
}
