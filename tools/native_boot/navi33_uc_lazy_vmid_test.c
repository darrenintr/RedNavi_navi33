// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors
//
// Live boot verification for lazy VMID allocation + virtual VM multiplexing (64 VMs -> 7 HW VMIDs):
//   Phase 1: Opens 16 user-client connections, checks RN_UC_INFO/RN_UC_CAPS, and verifies
//            zero HW VMIDs, zero VRAM page-table pages, and zero GART fence pages are consumed.
//   Phase 2: Opens 12 concurrent active VM connections (exceeding 7 HW VMIDs), maps BOs
//            (verifying VM slots allocate lazily with info.vmid == 0 before submission),
//            submits unique shader markers concurrently across all 12 connections in two rounds
//            so HW VMID eviction and retry/wait paths execute cleanly on hardware, verifies
//            outputs, telemetry counters, zero MMHUB/GFX faults, and clean teardown.
//
// Build:
//   clang -O1 -Wall -Wextra -Werror -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//       tools/native_boot/navi33_uc_lazy_vmid_test.c -o build/navi33_uc_lazy_vmid_test

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../RedNavi/rn_uapi.h"

#define PACKET3(op, n) ((3u << 30) | (((n) & 0x3FFFu) << 16) | (((op) & 0xFFu) << 8))
#define PACKET3_SET_SH_REG 0x76u
#define PACKET3_DISPATCH_DIRECT 0x15u

#define PHASE1_CONNS 16u
#define PHASE2_CONNS 12u
#define IB_OFFSET 0x000u
#define OUT_OFFSET 0x300u
#define SHADER_OFFSET 0x400u

static int read_prop_u32(io_service_t svc, CFStringRef propName, const char *key, uint32_t *out) {
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, propName, kCFAllocatorDefault, 0);
    if (!prop) return 0;
    int ok = 0;
    if (CFGetTypeID(prop) == CFDictionaryGetTypeID()) {
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
        if (k) {
            CFTypeRef val = CFDictionaryGetValue((CFDictionaryRef)prop, k);
            if (val && CFGetTypeID(val) == CFNumberGetTypeID()) {
                int64_t num = 0;
                if (CFNumberGetValue((CFNumberRef)val, kCFNumberSInt64Type, &num)) {
                    *out = (uint32_t)num;
                    ok = 1;
                }
            }
            CFRelease(k);
        }
    }
    CFRelease(prop);
    return ok;
}

typedef struct {
    uint32_t enabled, ready, lazy_vmid, vm_active, vm_peak, vm_max;
    uint32_t vmid_used, pool_free, pool_v1, gart_free, clients_active;
    uint32_t vmid_binds, vmid_evictions, vmid_waits, vmid_busy_fails, vmid_tainted;
    uint32_t fault_status, gfx_fault_status;
} snap_t;

static int take_snapshot(io_service_t svc, snap_t *s) {
    memset(s, 0, sizeof(*s));
    if (!read_prop_u32(svc, CFSTR("navi33-vm"), "enabled", &s->enabled)) return 0;
    read_prop_u32(svc, CFSTR("navi33-vm"), "ready", &s->ready);
    read_prop_u32(svc, CFSTR("navi33-vm"), "lazy_vmid", &s->lazy_vmid);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vm_active", &s->vm_active);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vm_peak", &s->vm_peak);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vm_max", &s->vm_max);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vmid_used", &s->vmid_used);
    read_prop_u32(svc, CFSTR("navi33-vm"), "pool_free", &s->pool_free);
    read_prop_u32(svc, CFSTR("navi33-vm"), "pool_v1", &s->pool_v1);
    read_prop_u32(svc, CFSTR("navi33-vm"), "clients_active", &s->clients_active);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vmid_binds", &s->vmid_binds);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vmid_evictions", &s->vmid_evictions);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vmid_waits", &s->vmid_waits);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vmid_busy_fails", &s->vmid_busy_fails);
    read_prop_u32(svc, CFSTR("navi33-vm"), "vmid_tainted", &s->vmid_tainted);
    read_prop_u32(svc, CFSTR("navi33-gart-pool"), "free_pages", &s->gart_free);
    read_prop_u32(svc, CFSTR("navi33-mmhub-vm"), "fault_status", &s->fault_status);
    read_prop_u32(svc, CFSTR("navi33-mmhub-vm"), "gfx_fault_status", &s->gfx_fault_status);
    return 1;
}

typedef struct {
    io_connect_t conn;
    uint32_t bo_handle;
    volatile uint32_t *cpu;
    mach_vm_size_t map_len;
    uint64_t va;
    struct rn_uc_compute_caps c_caps;
    uint32_t last_seq;
} vm_client_t;

static void write_marker_dispatch(vm_client_t *c, uint32_t marker, uint32_t *out_dwords) {
    const uint64_t shaderVa = c->va + SHADER_OFFSET;
    const uint64_t outVa = c->va + OUT_OFFSET;
    const uint32_t code[] = {
        0xbe8000ffu, (uint32_t)(outVa & 0xffffffffu),
        0xbe8100ffu, (uint32_t)(outVa >> 32),
        0x7e020280u, 0x7e0402ffu, marker,
        0xdc6a0000u, 0x00000201u, 0xbc7c0000u, 0xbfb00000u
    };
    for (uint32_t i = 0; i < sizeof(code) / sizeof(code[0]); i++)
        c->cpu[(SHADER_OFFSET / 4) + i] = code[i];
    for (uint32_t i = sizeof(code) / sizeof(code[0]); i < 64u; i++)
        c->cpu[(SHADER_OFFSET / 4) + i] = 0xbf9f0000u;

    uint32_t ib[64];
    uint32_t n = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 2); ib[n++] = c->c_caps.pgm_lo;
    ib[n++] = (uint32_t)(shaderVa >> 8); ib[n++] = (uint32_t)(shaderVa >> 40);
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 2); ib[n++] = c->c_caps.pgm_rsrc1;
    ib[n++] = 0x002c0000u; ib[n++] = 0x00000080u;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 1); ib[n++] = c->c_caps.pgm_rsrc3; ib[n++] = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 3); ib[n++] = c->c_caps.start_x;
    ib[n++] = 0; ib[n++] = 0; ib[n++] = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 3); ib[n++] = c->c_caps.num_workgroups_x;
    ib[n++] = 1; ib[n++] = 1; ib[n++] = 1;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 6); ib[n++] = c->c_caps.resource_limits;
    ib[n++] = 0; ib[n++] = 0xffffffffu; ib[n++] = 0xffffffffu;
    ib[n++] = 0; ib[n++] = 0xffffffffu; ib[n++] = 0xffffffffu;
    ib[n++] = PACKET3(PACKET3_DISPATCH_DIRECT, 3);
    ib[n++] = 1; ib[n++] = 1; ib[n++] = 1;
    ib[n++] = 0x00000001u | 0x00000004u | 0x00000040u | 0x00008000u;
    for (uint32_t i = 0; i < n; i++) c->cpu[(IB_OFFSET / 4) + i] = ib[i];
    c->cpu[OUT_OFFSET / 4] = 0xdead0000u;
    *out_dwords = n;
}

int main(void) {
    io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching("RedNaviProbe"));
    if (!svc) {
        fprintf(stderr, "FAIL: RedNaviProbe not found\n");
        return 1;
    }

    // Flush any stale IORegistry navi33-vm snapshot from steady-state RN_UC_VA_MAP
    // calls by existing clients (e.g. WindowServer) before recording baseline.
    io_connect_t warm = 0;
    if (IOServiceOpen(svc, mach_task_self(), 0, &warm) == KERN_SUCCESS) {
        IOServiceClose(warm);
    }

    snap_t base;
    if (!take_snapshot(svc, &base)) {
        fprintf(stderr, "FAIL: could not read navi33-vm properties\n");
        IOObjectRelease(svc);
        return 1;
    }
    if (!base.enabled || !base.ready || !base.lazy_vmid) {
        fprintf(stderr, "FAIL: lazy VMID mux not active (enabled=%u ready=%u lazy=%u)\n",
                base.enabled, base.ready, base.lazy_vmid);
        IOObjectRelease(svc);
        return 1;
    }
    printf("baseline: vm_active=%u/%u vmid_used=0x%x pool_free=%u pool_v1=%u gart_free=%u clients=%u binds=%u evict=%u\n",
           base.vm_active, base.vm_max, base.vmid_used, base.pool_free, base.pool_v1, base.gart_free,
           base.clients_active, base.vmid_binds, base.vmid_evictions);

    // Phase 1: open 16 connections without VA_MAP / FENCE_PAGE / SUBMIT.
    io_connect_t idle_conns[PHASE1_CONNS] = {0};
    for (uint32_t i = 0; i < PHASE1_CONNS; i++) {
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &idle_conns[i]);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: Phase 1 IOServiceOpen[%u] -> 0x%x\n", i, kr);
            for (uint32_t j = 0; j < i; j++) IOServiceClose(idle_conns[j]);
            IOObjectRelease(svc);
            return 1;
        }
        struct rn_uc_info info;
        size_t info_sz = sizeof(info);
        kr = IOConnectCallStructMethod(idle_conns[i], RN_UC_INFO, NULL, 0, &info, &info_sz);
        if (kr != KERN_SUCCESS || info.vmid != 0) {
            fprintf(stderr, "FAIL: Phase 1 RN_UC_INFO[%u] kr=0x%x vmid=%u (expected 0)\n", i, kr, info.vmid);
            for (uint32_t j = 0; j <= i; j++) IOServiceClose(idle_conns[j]);
            IOObjectRelease(svc);
            return 1;
        }
        struct rn_uc_caps caps;
        size_t caps_sz = sizeof(caps);
        kr = IOConnectCallStructMethod(idle_conns[i], RN_UC_CAPS, NULL, 0, &caps, &caps_sz);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: Phase 1 RN_UC_CAPS[%u] -> 0x%x\n", i, kr);
            for (uint32_t j = 0; j <= i; j++) IOServiceClose(idle_conns[j]);
            IOObjectRelease(svc);
            return 1;
        }
    }

    snap_t s1;
    take_snapshot(svc, &s1);
    printf("phase 1 (16 opens, pre-close): vm_active=%u vmid_used=0x%x pool_free=%u gart_free=%u clients=%u\n",
           s1.vm_active, s1.vmid_used, s1.pool_free, s1.gart_free, s1.clients_active);
    if (s1.vm_active != base.vm_active || s1.vmid_used != base.vmid_used ||
        s1.pool_free != base.pool_free || s1.gart_free != base.gart_free) {
        fprintf(stderr, "FAIL: Phase 1 leaked VM/PT/GART/VMID resources on bare IOServiceOpen\n");
        for (uint32_t i = 0; i < PHASE1_CONNS; i++) IOServiceClose(idle_conns[i]);
        IOObjectRelease(svc);
        return 1;
    }
    if (s1.clients_active != base.clients_active + PHASE1_CONNS) {
        fprintf(stderr, "FAIL: Phase 1 clients_active=%u (expected %u)\n",
                s1.clients_active, base.clients_active + PHASE1_CONNS);
        for (uint32_t i = 0; i < PHASE1_CONNS; i++) IOServiceClose(idle_conns[i]);
        IOObjectRelease(svc);
        return 1;
    }
    for (uint32_t i = 0; i < PHASE1_CONNS; i++) IOServiceClose(idle_conns[i]);
    take_snapshot(svc, &s1);
    if (s1.clients_active != base.clients_active) {
        fprintf(stderr, "FAIL: Phase 1 clients_active=%u after close (expected %u)\n",
                s1.clients_active, base.clients_active);
        IOObjectRelease(svc);
        return 1;
    }
    printf("Phase 1 PASS: 16 bare opens used 0 HW VMIDs, 0 PT pages, 0 GART fence pages.\n");

    // Phase 2: 12 active VMs multiplexed onto 7 HW VMIDs across 2 concurrent rounds.
    vm_client_t clients[PHASE2_CONNS];
    memset(clients, 0, sizeof(clients));
    int ok = 1;
    uint32_t opened = 0;
    for (uint32_t i = 0; i < PHASE2_CONNS; i++) {
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &clients[i].conn);
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: Phase 2 IOServiceOpen[%u] -> 0x%x\n", i, kr);
            ok = 0;
            break;
        }
        opened = i + 1;
        size_t csz = sizeof(clients[i].c_caps);
        if (IOConnectCallStructMethod(clients[i].conn, RN_UC_COMPUTE_CAPS, NULL, 0, &clients[i].c_caps, &csz) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: Phase 2 COMPUTE_CAPS[%u]\n", i);
            ok = 0;
            break;
        }
        struct rn_uc_bo_create bo_in = {4096, 0, 0};
        struct rn_uc_bo_info bo_out;
        size_t bsz = sizeof(bo_out);
        if (IOConnectCallStructMethod(clients[i].conn, RN_UC_BO_CREATE, &bo_in, sizeof(bo_in), &bo_out, &bsz) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: Phase 2 BO_CREATE[%u]\n", i);
            ok = 0;
            break;
        }
        clients[i].bo_handle = bo_out.handle;
        mach_vm_address_t addr = 0;
        mach_vm_size_t len = 0;
        if (IOConnectMapMemory64(clients[i].conn, clients[i].bo_handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: Phase 2 MapMemory[%u]\n", i);
            ok = 0;
            break;
        }
        clients[i].cpu = (volatile uint32_t *)(uintptr_t)addr;
        clients[i].map_len = len;
        memset((void *)(uintptr_t)addr, 0, (size_t)len);

        clients[i].va = 0x10000ull + (uint64_t)i * 0x10000ull;
        struct rn_uc_va_map vm = {
            .handle = clients[i].bo_handle,
            .flags = 0,
            .va = clients[i].va,
            .offset = 0,
            .size = 4096,
        };
        if (IOConnectCallStructMethod(clients[i].conn, RN_UC_VA_MAP, &vm, sizeof(vm), NULL, 0) != KERN_SUCCESS) {
            fprintf(stderr, "FAIL: Phase 2 VA_MAP[%u]\n", i);
            ok = 0;
            break;
        }

        // Virtual VM must exist now while HW VMID stays 0 until submit.
        struct rn_uc_info info;
        size_t isz = sizeof(info);
        if (IOConnectCallStructMethod(clients[i].conn, RN_UC_INFO, NULL, 0, &info, &isz) != KERN_SUCCESS || info.vmid != 0) {
            fprintf(stderr, "FAIL: Phase 2 info.vmid[%u]=%u before first submit (expected 0)\n", i, info.vmid);
            ok = 0;
            break;
        }
    }

    if (ok) {
        snap_t mapped;
        take_snapshot(svc, &mapped);
        printf("phase 2 (12 VMs mapped, pre-submit): vm_active=%u vm_peak=%u pool_free=%u gart_free=%u\n",
               mapped.vm_active, mapped.vm_peak, mapped.pool_free, mapped.gart_free);
        if (mapped.vm_active != base.vm_active + PHASE2_CONNS) {
            fprintf(stderr, "FAIL: expected vm_active=%u got %u\n", base.vm_active + PHASE2_CONNS, mapped.vm_active);
            ok = 0;
        }
    }

    for (uint32_t round = 0; round < 2 && ok; round++) {
        // Submit all 12 back-to-back first to exercise overlapping HW VMID reuse/eviction & waits.
        for (uint32_t i = 0; i < PHASE2_CONNS; i++) {
            uint32_t ndw = 0;
            const uint32_t marker = 0xC0DE0000u | (round << 8) | i;
            write_marker_dispatch(&clients[i], marker, &ndw);
            struct rn_uc_submit sub;
            memset(&sub, 0, sizeof(sub));
            sub.ib_va = clients[i].va + IB_OFFSET;
            sub.ib_dwords = ndw;
            struct rn_uc_submit_result res;
            size_t rsz = sizeof(res);
            kern_return_t kr = IOConnectCallStructMethod(clients[i].conn, RN_UC_SUBMIT, &sub, sizeof(sub), &res, &rsz);
            if (kr != KERN_SUCCESS) {
                fprintf(stderr, "FAIL: round %u submit[%u] -> 0x%x\n", round, i, kr);
                ok = 0;
                break;
            }
            clients[i].last_seq = res.seq;
        }
        for (uint32_t i = 0; i < PHASE2_CONNS && ok; i++) {
            struct rn_uc_wait_seq w = {clients[i].last_seq, 5000};
            struct rn_uc_wait_seq_result wres;
            size_t wsz = sizeof(wres);
            kern_return_t kr = IOConnectCallStructMethod(clients[i].conn, RN_UC_WAIT_SEQ, &w, sizeof(w), &wres, &wsz);
            const uint32_t marker = 0xC0DE0000u | (round << 8) | i;
            const uint32_t got = clients[i].cpu[OUT_OFFSET / 4];
            if (kr != KERN_SUCCESS || !wres.reached || wres.status != 0 || got != marker) {
                fprintf(stderr, "FAIL: round %u client[%u] kr=0x%x reached=%u status=%u got=0x%08x expected=0x%08x\n",
                        round, i, kr, wres.reached, wres.status, got, marker);
                ok = 0;
                break;
            }
        }
    }

    if (ok) {
        snap_t post_sub;
        take_snapshot(svc, &post_sub);
        printf("phase 2 (post-submit): binds=%u (+%u) evictions=%u (+%u) waits=%u busy_fails=%u tainted=0x%x fault=0x%x gfx_fault=0x%x\n",
               post_sub.vmid_binds, post_sub.vmid_binds - base.vmid_binds,
               post_sub.vmid_evictions, post_sub.vmid_evictions - base.vmid_evictions,
               post_sub.vmid_waits, post_sub.vmid_busy_fails, post_sub.vmid_tainted,
               post_sub.fault_status, post_sub.gfx_fault_status);
        if (post_sub.vmid_evictions <= base.vmid_evictions ||
            post_sub.vmid_tainted != 0 || post_sub.fault_status != 0 || post_sub.gfx_fault_status != 0) {
            fprintf(stderr, "FAIL: expected evictions > %u, tainted == 0, faults == 0\n", base.vmid_evictions);
            ok = 0;
        }
    }

    for (uint32_t i = 0; i < opened; i++) {
        if (clients[i].conn) IOServiceClose(clients[i].conn);
    }

    if (ok) {
        snap_t fin;
        take_snapshot(svc, &fin);
        printf("phase 2 (post-close): vm_active=%u vmid_used=0x%x pool_free=%u pool_v1=%u gart_free=%u clients=%u\n",
               fin.vm_active, fin.vmid_used, fin.pool_free, fin.pool_v1, fin.gart_free, fin.clients_active);
        if (fin.vm_active != base.vm_active || fin.pool_free != base.pool_free ||
            fin.gart_free != base.gart_free || fin.clients_active != base.clients_active) {
            fprintf(stderr, "FAIL: resource leak after closing 12 muxed clients\n");
            ok = 0;
        }
    }

    IOObjectRelease(svc);
    if (!ok) return 1;
    printf("navi33_uc_lazy_vmid_test: PASS\n");
    return 0;
}
