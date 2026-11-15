// SPDX-License-Identifier: BSD-3-Clause
// Why a buffer of VRAM is refused (checkpoint 0.0.99).
//
// The visible branch of the allocator of the driver has three steps that can
// refuse: the window the CPU reaches may be missing, the pool of visible
// VRAM may have no room for the request, and the sub-range of the window
// may not be mapped. Before this rung all of them were the same "-1", so a
// program that got no buffer could not say which one it was.
//
// The reasons the driver publishes (the property "vram-bo"):
//
//     0  none, the buffer was made
//     1  the card is not in its native state
//     2  the table of the buffers is full
//     3  the size is zero or above the limit
//     4  a visible buffer with no window to reach it
//     5  the pool of device-local VRAM has no room
//     6  the pool of CPU-visible VRAM has no room
//     7  the sub-range of the window has no descriptor
//     8  the sub-range of the window could not be mapped
//
// The program opens the user client, takes a small visible buffer (which
// must work), maps it into the program and reads it back (the CPU reaches
// the VRAM of the card through BAR0, write-combined), and then asks for a
// visible buffer that is bigger than the largest range of the pool, which
// must be refused with the reason 6.
//
// The second half does the same with the pool of device-local VRAM: the
// buffers of 1 GiB fill the range of the pool (7919 MiB on this card), the
// one that does not fit is refused with the reason 5, and the pool has to
// be whole again when the buffers are given back.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_vram_bo.c -o build/navi33_uc_vram_bo
//     ./build/navi33_uc_vram_bo
//
// The program ends with 0 when the refusal was counted with its reason, and
// with 1 when it was not.
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../RedNavi/rn_uapi.h"

#define SMALL_BUFFER  (1ull << 20)        // a visible buffer of 1 MiB: it fits in any range
#define TOO_LARGE     (220ull << 20)      // bigger than the largest range of the pool of this card (201 MiB)
#define DEV_BUFFER    (1ull << 30)        // a device-local buffer of 1 GiB: the largest one the driver takes
#define PATTERN       0x600dc0deu         // the value the buffer is written with and read back with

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

// What the driver publishes about the buffers of VRAM.
struct BoState {
    uint32_t ok;
    uint32_t failTotal;
    uint32_t lastReason;
    uint32_t lastSize;
    uint32_t lastLargest;
    uint32_t lastFree;
    uint32_t failVisPoolFull;
    uint32_t failPoolFull;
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

// What is left of the two pools of VRAM.
static int readVramFree(uint64_t *devFree, uint64_t *visFree)
{
    struct rn_uc_info info;
    memset(&info, 0, sizeof(info));
    size_t size = sizeof(info);
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_INFO, NULL, 0, &info, &size);
    if (kr != KERN_SUCCESS)
        return 0;
    *devFree = info.vram_free;
    *visFree = info.vram_vis_free;
    return 1;
}

static int readBoState(struct BoState *s)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc)
        return 0;
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("vram-bo"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop)
        return 0;
    int ok = 0;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFDictionaryRef d = (CFDictionaryRef)prop;
        ok = dictNumber(d, CFSTR("ok"), &s->ok) &&
             dictNumber(d, CFSTR("fail_total"), &s->failTotal) &&
             dictNumber(d, CFSTR("last_reason"), &s->lastReason) &&
             dictNumber(d, CFSTR("last_size"), &s->lastSize) &&
             dictNumber(d, CFSTR("last_largest_mib"), &s->lastLargest) &&
             dictNumber(d, CFSTR("last_free_mib"), &s->lastFree) &&
             dictNumber(d, CFSTR("fail_vis_pool_full"), &s->failVisPoolFull) &&
             dictNumber(d, CFSTR("fail_pool_full"), &s->failPoolFull);
    }
    CFRelease(prop);
    return ok;
}

int main(void)
{
    if (!openClient())
        return 1;

    // The property is written when a buffer is refused, so on a boot where
    // nothing has been refused yet it is not there: the counters before are
    // then zero.
    struct BoState before;
    memset(&before, 0, sizeof(before));
    if (!readBoState(&before))
        printf("before: no vram-bo property yet (nothing has been refused)\n");
    else
        printf("before: ok %u, refusals %u, last reason %u\n", before.ok, before.failTotal, before.lastReason);

    // A small visible buffer must work.
    struct rn_uc_bo_create in = {SMALL_BUFFER, RN_BO_VRAM_VISIBLE, 0};
    struct rn_uc_bo_info bo;
    size_t boSize = sizeof(bo);
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize);
    if (kr != KERN_SUCCESS) {
        printf("a visible buffer of 1 MiB was refused: 0x%x\n", kr);
        return 1;
    }
    printf("visible buffer: handle %u, placement %u, size %llu\n", bo.handle, bo.flags, (unsigned long long)bo.size);
    if (bo.flags != RN_BO_VRAM_VISIBLE) {
        printf("the buffer is not in the visible VRAM\n");
        return 1;
    }

    // The CPU must reach it: write-combined through BAR0.
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    kr = IOConnectMapMemory64(gConn, bo.handle, mach_task_self(), &addr, &len, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        printf("map the visible buffer: 0x%x\n", kr);
        return 1;
    }
    volatile uint32_t *buf = (volatile uint32_t *)(uintptr_t)addr;
    buf[0] = PATTERN;
    printf("the CPU wrote 0x%08x and reads 0x%08x\n", PATTERN, buf[0]);
    IOConnectUnmapMemory64(gConn, bo.handle, mach_task_self(), (mach_vm_address_t)addr);

    struct rn_uc_bo_free f = {bo.handle, 0};
    IOConnectCallStructMethod(gConn, RN_UC_BO_FREE, &f, sizeof(f), NULL, NULL);

    // A buffer that is bigger than the largest range of the pool must be refused.
    struct rn_uc_bo_create big = {TOO_LARGE, RN_BO_VRAM_VISIBLE, 0};
    struct rn_uc_bo_info bigBo;
    size_t bigSize = sizeof(bigBo);
    kr = IOConnectCallStructMethod(gConn, RN_UC_BO_CREATE, &big, sizeof(big), &bigBo, &bigSize);
    printf("a visible buffer of %llu MiB: 0x%x\n", (unsigned long long)(TOO_LARGE >> 20), kr);
    if (kr == KERN_SUCCESS) {
        printf("the buffer was made: the pool of visible VRAM is bigger than it should be\n");
        return 1;
    }

    struct BoState after;
    if (!readBoState(&after)) {
        printf("no vram-bo property\n");
        return 1;
    }
    printf("after: ok %u, refusals %u, last reason %u, last size %u, largest free %u MiB, free %u MiB\n",
           after.ok, after.failTotal, after.lastReason, after.lastSize, after.lastLargest, after.lastFree);
    printf("refused for the visible pool: %u\n", after.failVisPoolFull);

    // The counters of the refusals are exact (a refusal writes the
    // property at once), but the counter of the buffers that were made is
    // the one of the last write of the property: it has to have grown, not
    // to have grown by one.
    if (after.ok < before.ok + 1) {
        printf("the buffer that was made was not counted\n");
        return 1;
    }
    if (after.lastReason != 6) {
        printf("the refusal was not the pool of visible VRAM\n");
        return 1;
    }
    if (after.failVisPoolFull != before.failVisPoolFull + 1) {
        printf("the refusal was not counted\n");
        return 1;
    }
    if (after.lastSize != TOO_LARGE) {
        printf("the size of the request was not kept\n");
        return 1;
    }
    // The device-local pool: the buffers of 1 GiB fill the range of the pool
    // of this card, and the one that does not fit is refused with the reason
    // of that pool.
    uint64_t devFree0 = 0, visFree0 = 0;
    if (!readVramFree(&devFree0, &visFree0)) {
        printf("no RN_UC_INFO\n");
        return 1;
    }
    printf("the pools: device-local %llu MiB free, visible %llu MiB free\n",
           (unsigned long long)(devFree0 >> 20), (unsigned long long)(visFree0 >> 20));

    struct BoState beforeDev;
    memset(&beforeDev, 0, sizeof(beforeDev));
    readBoState(&beforeDev);

    uint32_t handles[16];
    uint32_t held = 0;
    int refused = 0;
    for (int i = 0; i < 12; i++) {
        struct rn_uc_bo_create dev = {DEV_BUFFER, RN_BO_VRAM, 0};
        struct rn_uc_bo_info devBo;
        size_t devSize = sizeof(devBo);
        kern_return_t r = IOConnectCallStructMethod(gConn, RN_UC_BO_CREATE, &dev, sizeof(dev), &devBo, &devSize);
        if (r != KERN_SUCCESS) {
            printf("a device-local buffer of 1 GiB: refused with 0x%x after %u of them\n", r, held);
            refused = 1;
            break;
        }
        handles[held++] = devBo.handle;
    }
    if (!refused) {
        printf("the pool of local VRAM took twelve buffers of 1 GiB\n");
        return 1;
    }

    struct BoState afterDev;
    if (!readBoState(&afterDev)) {
        printf("no vram-bo property\n");
        return 1;
    }
    printf("after: ok %u, refusals %u, last reason %u, last size %u, largest free %u MiB, free %u MiB\n",
           afterDev.ok, afterDev.failTotal, afterDev.lastReason, afterDev.lastSize,
           afterDev.lastLargest, afterDev.lastFree);
    if (afterDev.lastReason != 5) {
        printf("the refusal was not the pool of device-local VRAM\n");
        return 1;
    }
    if (afterDev.failPoolFull != beforeDev.failPoolFull + 1) {
        printf("the refusal of the device-local pool was not counted\n");
        return 1;
    }

    // The pool has to be whole again when the buffers are given back.
    for (uint32_t i = 0; i < held; i++) {
        struct rn_uc_bo_free f = {handles[i], 0};
        IOConnectCallStructMethod(gConn, RN_UC_BO_FREE, &f, sizeof(f), NULL, NULL);
    }
    uint64_t devFree1 = 0, visFree1 = 0;
    readVramFree(&devFree1, &visFree1);
    printf("the pools after the buffers are given back: device-local %llu MiB free, visible %llu MiB free\n",
           (unsigned long long)(devFree1 >> 20), (unsigned long long)(visFree1 >> 20));
    if (devFree1 != devFree0) {
        printf("the pool of local VRAM did not come back whole\n");
        return 1;
    }

    printf("PASS: the buffers that do not fit say why\n");
    return 0;
}
