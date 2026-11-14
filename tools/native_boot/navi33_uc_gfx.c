// SPDX-License-Identifier: BSD-3-Clause
// The graphics queue of Navi 33, from user space.
//
// The driver maps the kernel graphics queue through the MES (checkpoint
// 0.0.80) and the user client may submit to it. This program builds a
// command buffer of its own, submits it to the graphics queue, waits for
// the fence and reads back what the card wrote.
//
// The command buffer is the smallest thing the graphics queue can execute
// without a shader: a WRITE_DATA that puts a known word into a buffer of
// the program. That is not a picture. It proves that work submitted from
// user space runs on the graphics queue, that the queue takes its packets
// from the command buffer and that its fence comes back.
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "navi33_uc_common.h"

// PM4 (drivers/gpu/drm/amd/amdgpu/nvd.h): the packet header and the
// WRITE_DATA packet.
#define PACKET3(op, n) ((3u << 30) | (((n) & 0x3FFFu) << 16) | (((op) & 0xFFu) << 8))
#define PACKET3_WRITE_DATA 0x37u

// The word the card writes into the buffer of the program.
#define RN_EXPECTED_GFX_OUTPUT 0x5eed1234u

// Where the result word lives in the buffer of the program.
#define GFX_OUT_OFFSET 0x300u

int main(void) {
    io_connect_t c;
    if (!navi33OpenClient(&c)) return 1;

    struct rn_uc_info info;
    memset(&info, 0, sizeof(info));
    size_t infoSize = sizeof(info);
    if (IOConnectCallStructMethod(c, RN_UC_INFO, NULL, 0, &info, &infoSize) != KERN_SUCCESS) {
        printf("RN_UC_INFO: the driver did not answer\n");
        return 1;
    }
    printf("the graphics queue of the driver: %u\n", info.gfx_queue);
    if (!info.gfx_queue) {
        printf("the driver does not offer a graphics queue\n");
        return 1;
    }

    struct rn_uc_bo_create in = {4096, 0, 0};
    struct rn_uc_bo_info bo;
    size_t boSize = sizeof(bo);
    if (IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize) != KERN_SUCCESS) {
        printf("RN_UC_BO_CREATE: the driver did not answer\n");
        return 1;
    }
    printf("buffer: handle %u, gpu_va 0x%llx, size %llu\n", bo.handle,
           (unsigned long long)bo.gpu_va, (unsigned long long)bo.size);

    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    if (IOConnectMapMemory64(c, bo.handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS) {
        printf("map the buffer: failed\n");
        return 1;
    }
    volatile uint32_t *buf = (volatile uint32_t *)(uintptr_t)addr;
    memset((void *)(uintptr_t)addr, 0, (size_t)len);

    const uint64_t outVa = bo.gpu_va + GFX_OUT_OFFSET;

    // The command buffer: one WRITE_DATA into the result word of the
    // program. The zeros behind it pad the buffer to eight dwords, the
    // unit the command processor fetches in.
    uint32_t ib[8];
    uint32_t n = 0;
    ib[n++] = PACKET3(PACKET3_WRITE_DATA, 3);
    ib[n++] = (5u << 8) | (1u << 20);            // DST_SEL 5 (memory), WR_CONFIRM
    ib[n++] = (uint32_t)(outVa & 0xffffffffu);
    ib[n++] = (uint32_t)(outVa >> 32);
    ib[n++] = RN_EXPECTED_GFX_OUTPUT;
    while (n < 8) ib[n++] = 0;
    for (uint32_t i = 0; i < n; i++) buf[i] = ib[i];
    buf[GFX_OUT_OFFSET / 4] = 0xdead0000u;
    printf("command buffer: %u dwords at gpu_va 0x%llx, the result at 0x%llx\n", n,
           (unsigned long long)bo.gpu_va, (unsigned long long)outVa);

    struct rn_uc_submit sub;
    memset(&sub, 0, sizeof(sub));
    sub.ib_va = bo.gpu_va;
    sub.ib_dwords = n;
    sub.flags = RN_SUBMIT_GFX;
    struct rn_uc_submit_result res;
    size_t resSize = sizeof(res);
    if (IOConnectCallStructMethod(c, RN_UC_SUBMIT, &sub, sizeof(sub), &res, &resSize) != KERN_SUCCESS) {
        printf("RN_UC_SUBMIT: the driver did not take the command buffer\n");
        return 1;
    }
    printf("submitted to the graphics queue: seq 0x%08x\n", res.seq);

    struct rn_uc_wait_seq w = {res.seq, 5000};
    struct rn_uc_wait_seq_result wres;
    size_t wSize = sizeof(wres);
    const kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_WAIT_SEQ, &w, sizeof(w), &wres, &wSize);
    navi33LastWait = wres;
    printf("wait: 0x%x, reached %u, status %u\n", kr, wres.reached, wres.status);

    const uint32_t value = buf[GFX_OUT_OFFSET / 4];
    printf("the result in the program's own buffer: 0x%08x (expected 0x%08x)\n", value,
           RN_EXPECTED_GFX_OUTPUT);
    if (value == RN_EXPECTED_GFX_OUTPUT && wres.reached) {
        printf("PASS: the graphics queue ran the command buffer of the program and wrote the word\n");
        return 0;
    }
    printf("FAIL: the graphics queue did not write the word (the fence %s)\n",
           wres.reached ? "was reached" : "was not reached");
    return 1;
}
