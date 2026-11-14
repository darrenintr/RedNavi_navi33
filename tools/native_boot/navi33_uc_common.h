// SPDX-License-Identifier: BSD-3-Clause
// The parts the submit program and the reset program share: opening the user
// client, and running one compute command buffer that the program builds
// itself. The buffer is the program's own: the command buffer, the shader and
// the result all live in it, and the driver submits it to the compute queue
// the native path mapped.
#ifndef NAVI33_UC_COMMON_H
#define NAVI33_UC_COMMON_H

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../RedNavi/rn_uapi.h"

#define RN_EXPECTED_OUTPUT 0x600dc0deu

// PM4 (drivers/gpu/drm/amd/amdgpu/nvd.h): the packet header and the two
// packets a compute dispatch needs.
#define PACKET3(op, n) ((3u << 30) | (((n) & 0x3FFFu) << 16) | (((op) & 0xFFu) << 8))
#define PACKET3_SET_SH_REG 0x76u
#define PACKET3_DISPATCH_DIRECT 0x15u

// Where in the buffer of the program the three things live. The shader is
// 256-byte aligned, the way the driver places it.
#define IB_OFFSET 0x000u
#define OUT_OFFSET 0x300u
#define SHADER_OFFSET 0x400u

// What the last wait answered: the reach, the fence, and whether the
// hardware interrupt of the queue ended the wait.
static struct rn_uc_wait_seq_result navi33LastWait;

// The user client of the probe.
static int navi33OpenClient(io_connect_t *out) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOServiceMatching("RedNaviProbe"));
    if (!svc) { printf("no RedNaviProbe service\n"); return 0; }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, out);
    if (kr != KERN_SUCCESS) {
        printf("IOServiceOpen: 0x%x (administrator, or boot-arg rednavi_uc_anyone=1)\n", kr);
        return 0;
    }
    return 1;
}

// One command buffer, built and submitted by this program. Returns 1 when the
// GPU ran it: the value the shader stores is in the buffer of the program.
static __attribute__((unused)) int navi33RunOwnBuffer(io_connect_t c) {
    struct rn_uc_compute_caps caps;
    memset(&caps, 0, sizeof(caps));
    size_t capsSize = sizeof(caps);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_COMPUTE_CAPS, NULL, 0, &caps, &capsSize);
    if (kr != KERN_SUCCESS) { printf("RN_UC_COMPUTE_CAPS: 0x%x\n", kr); return 0; }
    printf("compute state: pgm_lo 0x%08x, pgm_rsrc1 0x%08x, pgm_rsrc3 0x%08x, "
           "start_x 0x%08x, num_workgroups_x 0x%08x, resource_limits 0x%08x, gc_base 0x%08x\n",
           caps.pgm_lo, caps.pgm_rsrc1, caps.pgm_rsrc3, caps.start_x,
           caps.num_workgroups_x, caps.resource_limits, caps.gc_base);

    struct rn_uc_bo_create in = {4096, 0, 0};
    struct rn_uc_bo_info bo;
    size_t boSize = sizeof(bo);
    kr = IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize);
    if (kr != KERN_SUCCESS) { printf("RN_UC_BO_CREATE: 0x%x\n", kr); return 0; }
    printf("buffer: handle %u, gpu_va 0x%llx, size %llu\n", bo.handle,
           (unsigned long long)bo.gpu_va, (unsigned long long)bo.size);

    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    kr = IOConnectMapMemory64(c, bo.handle, mach_task_self(), &addr, &len, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) { printf("map the buffer: 0x%x\n", kr); return 0; }
    volatile uint32_t *buf = (volatile uint32_t *)(uintptr_t)addr;
    memset((void *)(uintptr_t)addr, 0, (size_t)len);

    const uint64_t shaderVa = bo.gpu_va + SHADER_OFFSET;
    const uint64_t outVa = bo.gpu_va + OUT_OFFSET;

    // The shader: the GFX11 diagnostic shader, not vendor firmware. One
    // active lane stores 0x600dc0de at the address in s[0:1], waits for
    // the store, then ends.
    const uint32_t code[] = {
        0xbe8000ffu, (uint32_t)(outVa & 0xffffffffu),
        0xbe8100ffu, (uint32_t)(outVa >> 32),
        0x7e020280u, 0x7e0402ffu, 0x600dc0deu,
        0xdc6a0000u, 0x00000201u, 0xbc7c0000u, 0xbfb00000u
    };
    for (uint32_t i = 0; i < sizeof(code) / sizeof(code[0]); i++)
        buf[(SHADER_OFFSET / 4) + i] = code[i];
    for (uint32_t i = sizeof(code) / sizeof(code[0]); i < 64u; i++)
        buf[(SHADER_OFFSET / 4) + i] = 0xbf9f0000u;

    // The command buffer: the compute state and the dispatch.
    uint32_t ib[64];
    uint32_t n = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 2); ib[n++] = caps.pgm_lo;
    ib[n++] = (uint32_t)(shaderVa >> 8); ib[n++] = (uint32_t)(shaderVa >> 40);
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 2); ib[n++] = caps.pgm_rsrc1;
    ib[n++] = 0x002c0000u; ib[n++] = 0x00000080u;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 1); ib[n++] = caps.pgm_rsrc3; ib[n++] = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 3); ib[n++] = caps.start_x;
    ib[n++] = 0; ib[n++] = 0; ib[n++] = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 3); ib[n++] = caps.num_workgroups_x;
    ib[n++] = 1; ib[n++] = 1; ib[n++] = 1;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 6); ib[n++] = caps.resource_limits;
    ib[n++] = 0; ib[n++] = 0xffffffffu; ib[n++] = 0xffffffffu;
    ib[n++] = 0; ib[n++] = 0xffffffffu; ib[n++] = 0xffffffffu;
    ib[n++] = PACKET3(PACKET3_DISPATCH_DIRECT, 3);
    ib[n++] = 1; ib[n++] = 1; ib[n++] = 1;
    ib[n++] = 0x00000001u | 0x00000004u | 0x00000040u | 0x00008000u;
    for (uint32_t i = 0; i < n; i++) buf[(IB_OFFSET / 4) + i] = ib[i];
    buf[(OUT_OFFSET / 4)] = 0xdead0000u;
    printf("command buffer: %u dwords at gpu_va 0x%llx, shader at 0x%llx, result at 0x%llx\n",
           n, (unsigned long long)(bo.gpu_va + IB_OFFSET),
           (unsigned long long)shaderVa, (unsigned long long)outVa);

    struct rn_uc_submit sub;
    memset(&sub, 0, sizeof(sub));
    sub.ib_va = bo.gpu_va + IB_OFFSET;
    sub.ib_dwords = n;
    struct rn_uc_submit_result res;
    size_t resSize = sizeof(res);
    kr = IOConnectCallStructMethod(c, RN_UC_SUBMIT, &sub, sizeof(sub), &res, &resSize);
    if (kr != KERN_SUCCESS) { printf("RN_UC_SUBMIT: 0x%x\n", kr); return 0; }
    printf("submitted: seq %u\n", res.seq);

    struct rn_uc_wait_seq w = {res.seq, 2000};
    struct rn_uc_wait_seq_result wres;
    size_t wSize = sizeof(wres);
    kr = IOConnectCallStructMethod(c, RN_UC_WAIT_SEQ, &w, sizeof(w), &wres, &wSize);
    navi33LastWait = wres;
    printf("wait: 0x%x, reached %u, status %u, served by the interrupt %u\n", kr, wres.reached, wres.status,
           wres.served_by_irq);

    const uint32_t value = buf[OUT_OFFSET / 4];
    printf("the result in the program's own buffer: 0x%08x (expected 0x%08x)\n",
           value, RN_EXPECTED_OUTPUT);
    return value == RN_EXPECTED_OUTPUT && wres.reached;
}

#endif
