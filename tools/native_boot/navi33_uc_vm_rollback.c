// SPDX-License-Identifier: BSD-3-Clause
// The rollback of a mapping that fails in the middle (checkpoint 0.0.98),
// and the tables it took (checkpoint 0.0.100).
//
// The pool of the table pages of the user VMIDs is 256 pages. A connection
// that maps more than that needs must be left with nothing mapped, not with
// the pages it got before the failure: a page the program never got must not
// stay reachable by the GPU, and a buffer that is freed later must not stay
// reachable either. The tables that the failed mapping took go back to the
// pool as well, the way Linux gives the tables of a failed mapping back
// (amdgpu_vm_map_to_gpu gives the pages of vm_allocated_pages back): a
// connection that ran out of tables must not be dead after that.
//
// The program opens the user client (which takes a VMID of its own) and maps
// buffers of device-local VRAM one after another, each of them at an address
// of its own so that none of them shares a page table with the one before.
// The buffers are in VRAM on purpose: they take no page of the GART window,
// so what runs out is the pool of the table pages and the mapping fails in
// the middle of a range. The counters the driver publishes say how many
// mappings were taken back, how many pages were involved and how many table
// pages went back to the pool.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_vm_rollback.c -o build/navi33_uc_vm_rollback
//     ./build/navi33_uc_vm_rollback
//
// The program ends with 0 when a mapping failed, was taken back and gave
// its tables back, and with 1 when it did not.
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../RedNavi/rn_uapi.h"

#define MAP_SIZE   (64ull << 20)      // a mapping big enough to need 32 page tables of its own
#define SMALL_MAP  (32ull << 20)      // a mapping that has to work after the failure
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
struct VmState {
    uint32_t rollbacks;
    uint32_t rollbackPages;
    uint32_t rollbackTables;
    uint32_t rollbackTablesHeld;
    uint32_t poolFree;
    uint32_t mapped;
};

static int dictNumber(CFDictionaryRef d, CFStringRef key, uint32_t *out)
{
    CFNumberRef n = (CFNumberRef)CFDictionaryGetValue(d, key);
    if (!n || CFGetTypeID(n) != CFNumberGetTypeID())
        return 0;
    int64_t v = 0;
    if (!CFNumberGetValue(n, kCFNumberSInt64Type, &v))
        return 0;
    *out = (uint32_t)v;
    return 1;
}

static int readVm(struct VmState *s)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) return 0;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("navi33-vm"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) return 0;
    int ok = 0;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFDictionaryRef d = (CFDictionaryRef)prop;
        ok = dictNumber(d, CFSTR("map_rollbacks"), &s->rollbacks) &&
             dictNumber(d, CFSTR("map_rollback_pages"), &s->rollbackPages) &&
             dictNumber(d, CFSTR("map_rollback_tables"), &s->rollbackTables) &&
             dictNumber(d, CFSTR("map_rollback_tables_held"), &s->rollbackTablesHeld) &&
             dictNumber(d, CFSTR("pool_free"), &s->poolFree) &&
             dictNumber(d, CFSTR("mapped"), &s->mapped);
    }
    CFRelease(prop);
    return ok;
}

// A buffer of device-local VRAM of the given size.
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

static void freeBuffer(uint32_t handle)
{
    struct rn_uc_bo_free f = {handle, 0};
    IOConnectCallStructMethod(gConn, RN_UC_BO_FREE, &f, sizeof(f), NULL, NULL);
}

int main(void)
{
    if (!openClient())
        return 1;
    struct VmState start;
    if (!readVm(&start)) {
        printf("no navi33-vm property\n");
        return 1;
    }
    printf("before: rollbacks %u, rollback pages %u, rollback tables %u, pool free %u, mapped %u\n",
           start.rollbacks, start.rollbackPages, start.rollbackTables, start.poolFree, start.mapped);

    int refused = 0;
    uint32_t freeBeforeFail = 0;
    uint32_t mappedBeforeFail = 0;
    for (int i = 0; i < 32; i++) {
        struct VmState before;
        readVm(&before);
        uint32_t handle = 0;
        if (!makeBuffer(MAP_SIZE, &handle)) {
            printf("mapping %d: the buffer was refused\n", i);
            break;
        }
        struct rn_uc_va_map map = {handle, 0, VA_START + (uint64_t)i * VA_STRIDE, 0, MAP_SIZE};
        kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_VA_MAP, &map, sizeof(map), NULL, NULL);
        struct VmState after;
        readVm(&after);
        printf("mapping %d at 0x%llx: %s, pool free %u, mapped %u\n", i,
               (unsigned long long)map.va, kr == KERN_SUCCESS ? "mapped" : "refused", after.poolFree, after.mapped);
        if (kr != KERN_SUCCESS) {
            refused = 1;
            freeBeforeFail = before.poolFree;
            mappedBeforeFail = before.mapped;
            freeBuffer(handle);
            break;
        }
    }

    struct VmState after;
    if (!readVm(&after)) {
        printf("no navi33-vm property\n");
        return 1;
    }
    printf("after:  rollbacks %u, rollback pages %u, rollback tables %u, rollback tables held %u, pool free %u, mapped %u\n",
           after.rollbacks, after.rollbackPages, after.rollbackTables, after.rollbackTablesHeld, after.poolFree, after.mapped);
    printf("taken back: %u mappings, %u pages, %u tables\n",
           after.rollbacks - start.rollbacks, after.rollbackPages - start.rollbackPages,
           after.rollbackTables - start.rollbackTables);

    if (!refused) {
        printf("no mapping was refused: the pool was big enough\n");
        return 1;
    }
    if (after.rollbacks == start.rollbacks || after.rollbackPages == start.rollbackPages) {
        printf("the mapping was refused but nothing was taken back\n");
        return 1;
    }
    if (after.mapped != mappedBeforeFail) {
        printf("the pages of the mapping that failed are still mapped\n");
        return 1;
    }
    // The tables of the mapping that failed went back to the pool.
    if (after.rollbackTables == start.rollbackTables) {
        printf("the tables of the failed mapping did not go back to the pool\n");
        return 1;
    }
    if (after.rollbackTablesHeld != start.rollbackTablesHeld) {
        printf("the tables of the failed mapping were held: the firmware did not take the invalidation\n");
        return 1;
    }
    if (after.poolFree != freeBeforeFail) {
        printf("the pool of the table pages is not what it was before the failed mapping\n");
        return 1;
    }

    // The connection is still alive: a smaller mapping has to work.
    uint32_t handle = 0;
    if (!makeBuffer(SMALL_MAP, &handle)) {
        printf("the connection cannot get a buffer any more\n");
        return 1;
    }
    struct rn_uc_va_map map = {handle, 0, VA_START + 8ull * VA_STRIDE, 0, SMALL_MAP};
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_VA_MAP, &map, sizeof(map), NULL, NULL);
    printf("a mapping of %llu MiB after the failure: %s\n", (unsigned long long)(SMALL_MAP >> 20),
           kr == KERN_SUCCESS ? "mapped" : "refused");
    freeBuffer(handle);
    if (kr != KERN_SUCCESS) {
        printf("the connection is dead after the failed mapping\n");
        return 1;
    }

    IOServiceClose(gConn);
    printf("PASS: the mapping that failed left nothing behind and the connection lives on\n");
    return 0;
}
