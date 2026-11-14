// Reads what the Navi 33 GPU wrote, from a user process.
//
// Two things are read:
//
//   (default) the buffer the native path computed into at boot (the memory
//     type RN_UC_MEMORY_COMPUTE_OUT): the result of the compute, in the
//     address space of a program that never touched the card.
//
//   own     a buffer of this connection: the program asks the driver for one
//     (RN_UC_BO_CREATE), asks the driver to run the compute into it
//     (RN_UC_NATIVE_COMPUTE) and maps it (IOConnectMapMemory64). The buffer
//     is the program's own, and the value in it is the GPU's.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_read.c -o build/navi33_uc_read
//     sudo ./build/navi33_uc_read            (or boot with rednavi_uc_anyone=1)
//     ./build/navi33_uc_read own
//
// The expected value is the magic the driver asked the GPU to write
// (0x600dc0de). The buffer holds 0xdead0000 when the dispatch never ran, so
// the two are told apart.
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../RedNavi/rn_uapi.h"

#define RN_EXPECTED_OUTPUT 0x600dc0deu
#define RN_PREFILL_OUTPUT  0xdead0000u

// A buffer of this connection, computed into by the driver, read by the
// program.
static int ownBufferTest(io_connect_t c) {
    struct rn_uc_bo_create in = {4096, 0, 0};
    struct rn_uc_bo_info bo;
    size_t boSize = sizeof(bo);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize);
    if (kr != KERN_SUCCESS) { printf("create a buffer: 0x%x\n", kr); return 0; }
    printf("buffer: handle %u, gpu_va 0x%llx, size %llu\n", bo.handle,
           (unsigned long long)bo.gpu_va, (unsigned long long)bo.size);

    struct rn_uc_native_compute nc = {bo.handle, 0};
    struct rn_uc_native_compute_result res;
    size_t resSize = sizeof(res);
    kr = IOConnectCallStructMethod(c, RN_UC_NATIVE_COMPUTE, &nc, sizeof(nc), &res, &resSize);
    if (kr != KERN_SUCCESS) { printf("native compute: 0x%x\n", kr); return 0; }
    printf("compute: status %u, value 0x%08x (before 0x%08x), fence 0x%08x, "
           "submit_rc %d, polls %u, gpu_va 0x%llx\n",
           res.status, res.value, res.value_before, res.fence, (int)res.submit_rc,
           res.polls, (unsigned long long)res.gpu_va);
    if (res.status != 0) { printf("the driver refused, or the dispatch failed\n"); return 0; }

    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    kr = IOConnectMapMemory64(c, bo.handle, mach_task_self(), &addr, &len, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) { printf("map the buffer: 0x%x\n", kr); return 0; }
    printf("mapped %llu bytes at 0x%llx\n", (unsigned long long)len,
           (unsigned long long)addr);
    const volatile uint32_t *out = (const volatile uint32_t *)(uintptr_t)addr;
    const uint32_t value = out[0];
    printf("the program's own buffer holds 0x%08x (expected 0x%08x)\n",
           value, RN_EXPECTED_OUTPUT);
    return value == RN_EXPECTED_OUTPUT ? 1 : 0;
}

// The buffer the native path computed into at boot.
static int nativeBufferTest(io_connect_t c) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    kern_return_t kr = IOConnectMapMemory64(c, RN_UC_MEMORY_COMPUTE_OUT, mach_task_self(),
                                             &addr, &len, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        printf("map the compute output: 0x%x (the native path has to be up: rnsmu=5)\n", kr);
        return 0;
    }
    printf("mapped %llu bytes at 0x%llx\n", (unsigned long long)len,
           (unsigned long long)addr);
    const volatile uint32_t *out = (const volatile uint32_t *)(uintptr_t)addr;
    const uint32_t value = out[0];
    printf("first dword: 0x%08x (expected 0x%08x)\n", value, RN_EXPECTED_OUTPUT);
    if (value == RN_PREFILL_OUTPUT)
        printf("the buffer still holds the value the driver filled it with: "
               "the GPU did not write it\n");
    return value == RN_EXPECTED_OUTPUT ? 1 : 0;
}

int main(int argc, char **argv) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOServiceMatching("RedNaviProbe"));
    if (!svc) { printf("no RedNaviProbe service\n"); return 1; }
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
    if (kr != KERN_SUCCESS) {
        printf("IOServiceOpen: 0x%x (administrator, or boot-arg rednavi_uc_anyone=1)\n", kr);
        return 1;
    }

    struct rn_uc_info info;
    memset(&info, 0, sizeof(info));
    size_t infoSize = sizeof(info);
    kr = IOConnectCallStructMethod(c, RN_UC_INFO, NULL, 0, &info, &infoSize);
    if (kr == KERN_SUCCESS)
        printf("driver: version %u, gart 0x%llx, doorbell %u, vmid %u\n",
               info.version, (unsigned long long)info.gart_base,
               info.doorbell_mapped, info.vmid);
    else
        printf("RN_UC_INFO: 0x%x\n", kr);

    const int own = argc > 1 && !strcmp(argv[1], "own");
    const int ok = own ? ownBufferTest(c) : nativeBufferTest(c);
    printf("%s\n", ok ? "PASS: the GPU's own result is in the program's address space"
                       : "FAIL");
    IOServiceClose(c);
    return ok ? 0 : 1;
}
