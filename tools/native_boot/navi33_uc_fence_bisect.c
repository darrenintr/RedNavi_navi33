// Which step of the bridge's work kills the fence of a connection on the
// Navi 33 (checkpoint 0.0.93, the search for the root cause).
//
// The probe (tools/native_boot/navi33_uc_vm_probe.c) saw the fence come
// back; the bridge (mesa-bridge/test/bridge_test.c) did not. The program
// walks the bridge's steps one at a time and says after every step whether
// the fence of the connection is still there:
//
//   base   one buffer, the command buffer and its result in the same page
//          at 0x10000 (the probe's layout)
//   high   the command buffer at 0x10000 and the result in a page of the
//          upper half at 0xffff800000000000 (the bridge's layout)
//   map64  high, and a 64 MB buffer mapped at 0xffff800000200000, which
//          the table pool of the VMID cannot hold (the bridge's -102)
//   fault  high, and a dispatch that stores into a page that is not mapped,
//          followed by a good dispatch (the bridge's faulting 64 MB store)
//   two    base, but in a second connection: the first one is kept open and
//          holds the VMID 1, so the work runs in the VMID 2. A fence that
//          comes back in the second connection and not in the first is a
//          fault of the VMID that was used before, not of the queue.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_fence_bisect.c -o build/navi33_uc_fence_bisect
//     ./build/navi33_uc_fence_bisect base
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

#define CODE_VA 0x10000ull
#define DATA_VA 0xffff800000000000ull
#define BIG_VA 0xffff800000200000ull
#define SHADER_OFF 0x100u
#define IB_OFF 0x000u

static struct rn_uc_compute_caps gCaps;

static kern_return_t open_client(io_connect_t *out) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) return kIOReturnNoDevice;
    if (IOServiceOpen(svc, mach_task_self(), 0, out) != KERN_SUCCESS) return kIOReturnNotPrivileged;
    return KERN_SUCCESS;
}

static void diag(io_connect_t c, const char *when, uint32_t clear) {
    struct rn_uc_diag_req req = {clear, 0};
    struct rn_uc_diag d;
    memset(&d, 0, sizeof(d));
    size_t size = sizeof(d);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_DIAG, &req, sizeof(req), &d, &size);
    printf("  %s: 0x%x, seq_submitted %u, seq_signaled %u, fault_status 0x%x, "
           "fault address 0x%llx, cp_stat 0x%x, hqd_active %u, hqd_rptr %u, hqd_wptr %u, "
           "queue_resets %u, flush_failures %u, ring_rptr_word %u, ring_wptr_word %u, "
           "driver_wptr %u, grbm_status 0x%x\n",
           when, kr, d.seq_submitted, d.seq_signaled, d.fault_status,
           (unsigned long long)d.fault_addr_lo | ((unsigned long long)d.fault_addr_hi << 32),
           d.cp_stat, d.hqd_active, d.hqd_rptr, d.hqd_wptr, d.queue_resets, d.flush_failures,
           d.ring_rptr_word, d.ring_wptr_word, d.driver_wptr, d.grbm_status);
}

// What the two memory hubs say about the VMID of this connection, read while the connection is alive.
static void showMmhub(void) {
    FILE *f = popen("ioreg -rn RedNaviProbe -l -x 2>/dev/null | grep navi33-mmhub-vm", "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof(line), f)) printf("  the hubs say: %s", line);
    pclose(f);
}

static io_connect_t gConn;

// Read up to 64 dwords of VRAM at a byte offset.
static uint32_t peek(uint64_t offset, uint32_t count, uint32_t *out) {
    struct rn_uc_vram_peek in = {offset, count, 0};
    struct rn_uc_vram_peek_result res;
    size_t size = sizeof(res);
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_VRAM_PEEK, &in, sizeof(in), &res, &size);
    if (kr != KERN_SUCCESS) { printf("    the peek of 0x%llx failed: 0x%x\n", (unsigned long long)offset, kr); return 0; }
    for (uint32_t i = 0; i < count; i++) out[i] = res.v[i];
    return count;
}

// The entries of a table: each one is 64 bits, the offset of the next table with the valid bit.
static uint32_t readEntries(uint64_t table, uint64_t *out, uint32_t max) {
    uint32_t done = 0;
    while (done < max) {
        uint32_t chunk = max - done;
        if (chunk > 32) chunk = 32;
        uint32_t dw[64];
        if (!peek(table + (uint64_t)done * 8ull, chunk * 2, dw)) break;
        for (uint32_t i = 0; i < chunk; i++)
            out[done + i] = (uint64_t)dw[2 * i] | ((uint64_t)dw[2 * i + 1] << 32);
        done += chunk;
    }
    return done;
}

// Every page the tree of the VMID holds, read back out of the VRAM.
static uint32_t dumpTree(uint64_t root) {
    uint32_t pages = 0;
    uint64_t e2[512], e1[512], e0[512], pte[512];
    printf("  the tree at 0x%llx:\n", (unsigned long long)root);
    if (!readEntries(root, e2, 512)) { printf("    the root cannot be read\n"); return 0; }
    for (uint32_t i = 0; i < 512; i++) {
        if (!(e2[i] & 1)) continue;
        readEntries(e2[i] & 0x0000fffffffff000ull, e1, 512);
        for (uint32_t j = 0; j < 512; j++) {
            if (!(e1[j] & 1)) continue;
            readEntries(e1[j] & 0x0000fffffffff000ull, e0, 512);
            for (uint32_t k = 0; k < 512; k++) {
                if (!(e0[k] & 1)) continue;
                readEntries(e0[k] & 0x0000fffffffff000ull, pte, 512);
                for (uint32_t s = 0; s < 512; s++) {
                    if (!(pte[s] & 1)) continue;
                    const uint64_t va = ((((uint64_t)i << 27) | ((uint64_t)j << 18) |
                                         ((uint64_t)k << 9) | s) * 4096ull);
                    printf("    page va 0x%012llx -> pte 0x%016llx (address %llx)\n",
                           (unsigned long long)va, (unsigned long long)pte[s],
                           (unsigned long long)(pte[s] & 0x0000fffffffff000ull));
                    pages++;
                }
            }
        }
    }
    printf("    %u page(s)\n", pages);
    return pages;
}

// The GART window's table of the card: one entry of 8 bytes per page of the window.
static void dumpGart(uint64_t gartBase, uint64_t from, uint64_t to) {
    printf("  the GART table (the window at 0x%llx), the pages %llu to %llu:\n",
           (unsigned long long)gartBase, (unsigned long long)from, (unsigned long long)to);
    for (uint64_t p = from; p <= to; p++) {
        uint32_t dw[2];
        if (!peek(0xff00000ull + p * 8ull, 2, dw)) { printf("    cannot be read\n"); return; }
        const uint64_t pte = (uint64_t)dw[0] | ((uint64_t)dw[1] << 32);
        if (!pte) { printf("    page %llu: invalid\n", (unsigned long long)p); continue; }
        printf("    page %llu (va 0x%llx): pte 0x%016llx (address %llx)\n",
               (unsigned long long)p, (unsigned long long)(gartBase + p * 4096ull),
               (unsigned long long)pte, (unsigned long long)(pte & 0x0000fffffffff000ull));
    }
}

// A buffer of host memory and a pointer to it.
static uint32_t make_bo(io_connect_t c, uint64_t size, volatile uint32_t **cpu) {
    struct rn_uc_bo_create in = {size, 0, 0};
    struct rn_uc_bo_info bo;
    memset(&bo, 0, sizeof(bo));
    size_t boSize = sizeof(bo);
    if (IOConnectCallStructMethod(c, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize) != KERN_SUCCESS)
        return 0;
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    if (IOConnectMapMemory64(c, bo.handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS)
        return 0;
    *cpu = (volatile uint32_t *)(uintptr_t)addr;
    memset((void *)(uintptr_t)addr, 0, (size_t)len);
    return bo.handle;
}

static kern_return_t va_map(io_connect_t c, uint32_t handle, uint64_t va, uint64_t size) {
    struct rn_uc_va_map vm;
    memset(&vm, 0, sizeof(vm));
    vm.handle = handle;
    vm.va = va;
    vm.offset = 0;
    vm.size = size;
    return IOConnectCallStructMethod(c, RN_UC_VA_MAP, &vm, sizeof(vm), NULL, 0);
}

// The command buffer: the shader that stores 0x600dc0de into out_va.
static uint32_t build_ib(volatile uint32_t *code, uint64_t shader_va, uint64_t out_va) {
    const uint32_t shader[11] = {0xbe8000ffu, (uint32_t)out_va, 0xbe8100ffu, (uint32_t)(out_va >> 32),
                                 0x7e020280u, 0x7e0402ffu, 0x600dc0deu,
                                 0xdc6a0000u, 0x00000201u, 0xbc7c0000u, 0xbfb00000u};
    for (int i = 0; i < 64; i++)
        code[SHADER_OFF / 4 + i] = i < 11 ? shader[i] : 0xbf9f0000u;
    uint32_t ib[64], n = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 2); ib[n++] = gCaps.pgm_lo;
    ib[n++] = (uint32_t)(shader_va >> 8); ib[n++] = (uint32_t)(shader_va >> 40);
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 2); ib[n++] = gCaps.pgm_rsrc1;
    ib[n++] = 0x002c0000u; ib[n++] = 0x00000080u;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 1); ib[n++] = gCaps.pgm_rsrc3; ib[n++] = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 3); ib[n++] = gCaps.start_x;
    ib[n++] = 0; ib[n++] = 0; ib[n++] = 0;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 3); ib[n++] = gCaps.num_workgroups_x;
    ib[n++] = 1; ib[n++] = 1; ib[n++] = 1;
    ib[n++] = PACKET3(PACKET3_SET_SH_REG, 6); ib[n++] = gCaps.resource_limits;
    ib[n++] = 0; ib[n++] = 0xffffffffu; ib[n++] = 0xffffffffu;
    ib[n++] = 0; ib[n++] = 0xffffffffu; ib[n++] = 0xffffffffu;
    ib[n++] = PACKET3(PACKET3_DISPATCH_DIRECT, 3);
    ib[n++] = 1; ib[n++] = 1; ib[n++] = 1;
    ib[n++] = 0x00000001u | 0x00000004u | 0x00000040u | 0x00008000u;
    for (uint32_t i = 0; i < n; i++) code[IB_OFF / 4 + i] = ib[i];
    return n;
}

// Submits and waits for the fence; says whether the fence came back.
static uint32_t submit_and_wait(io_connect_t c, uint64_t ib_va, uint32_t dwords, uint32_t timeout_ms, const char *what) {
    struct rn_uc_submit sub;
    memset(&sub, 0, sizeof(sub));
    sub.ib_va = ib_va;
    sub.ib_dwords = dwords;
    struct rn_uc_submit_result res;
    memset(&res, 0, sizeof(res));
    size_t resSize = sizeof(res);
    kern_return_t kr = IOConnectCallStructMethod(c, RN_UC_SUBMIT, &sub, sizeof(sub), &res, &resSize);
    printf("  %s: submit 0x%x, seq %u\n", what, kr, res.seq);
    showMmhub();
    if (kr != KERN_SUCCESS) return 0;
    struct rn_uc_wait_seq w = {res.seq, timeout_ms};
    struct rn_uc_wait_seq_result wres;
    memset(&wres, 0, sizeof(wres));
    size_t wSize = sizeof(wres);
    kr = IOConnectCallStructMethod(c, RN_UC_WAIT_SEQ, &w, sizeof(w), &wres, &wSize);
    printf("  %s: wait 0x%x, reached %u, signaled %u, status %u, served by the interrupt %u\n",
           what, kr, wres.reached, wres.signaled, wres.status, wres.served_by_irq);
    return wres.reached;
}

// The work of one connection: map the buffers, submit, wait for the fence.
static uint32_t run(io_connect_t c, const char *scen, const char *label) {
    struct rn_uc_info info;
    memset(&info, 0, sizeof(info));
    size_t infoSize = sizeof(info);
    IOConnectCallStructMethod(c, RN_UC_INFO, NULL, 0, &info, &infoSize);
    printf("%s: vmid %u, the GART window at 0x%llx\n", label, info.vmid, (unsigned long long)info.gart_base);
    diag(c, "the fault before the work (and it is cleared)", RN_UC_DIAG_CLEAR_FAULT);

    volatile uint32_t *code = NULL, *data = NULL;
    uint32_t code_h = 0, data_h = 0;
    uint64_t out_va = 0;
    if (strcmp(scen, "base") == 0) {
        code_h = make_bo(c, 4096, &code);
        printf("  one buffer, handle %u\n", code_h);
        kern_return_t kr = va_map(c, code_h, CODE_VA, 4096);
        printf("  map it at 0x%llx: 0x%x\n", (unsigned long long)CODE_VA, kr);
        out_va = CODE_VA + 0x300;
    } else {
        code_h = make_bo(c, 4096, &code);
        data_h = make_bo(c, 4096, &data);
        printf("  two buffers, handles %u and %u\n", code_h, data_h);
        kern_return_t kr = va_map(c, code_h, CODE_VA, 4096);
        printf("  map the code at 0x%llx: 0x%x\n", (unsigned long long)CODE_VA, kr);
        kr = va_map(c, data_h, DATA_VA, 4096);
        printf("  map the data at 0x%llx: 0x%x\n", (unsigned long long)DATA_VA, kr);
        out_va = DATA_VA;
    }
    if (!code) { printf("no buffer\n"); return 0; }
    dumpTree(0xfdfe000);
    dumpGart(info.gart_base, 0xc3b0, 0xc3c0);

    if (strcmp(scen, "map64") == 0) {
        volatile uint32_t *big = NULL;
        uint32_t big_h = make_bo(c, 64ull << 20, &big);
        printf("  the 64 MB buffer: handle %u\n", big_h);
        kern_return_t kr = va_map(c, big_h, BIG_VA, 64ull << 20);
        printf("  map 64 MB at 0x%llx: 0x%x\n", (unsigned long long)BIG_VA, kr);
    }

    const uint32_t n = build_ib(code, CODE_VA + SHADER_OFF, out_va);
    if (strcmp(scen, "fault") == 0) {
        const uint32_t nb = build_ib(code, CODE_VA + SHADER_OFF, BIG_VA);
        printf("  the bad dispatch stores into 0x%llx, which is not mapped\n", (unsigned long long)BIG_VA);
        submit_and_wait(c, CODE_VA + IB_OFF, nb, 1000, "the bad dispatch");
        diag(c, "the fault after the bad dispatch", 0);
    }

    if (data) data[0] = 0xdead0000u;
    const uint32_t reached = submit_and_wait(c, CODE_VA + IB_OFF, n, 3000, "the good dispatch");
    printf("  the result the shader stored: 0x%08x (expected 0x600dc0de)\n",
           data ? data[0] : code[0x300 / 4]);
    diag(c, "the fault after the work", 0);
    printf("  %s: the fence %s\n", label, reached ? "came back" : "did NOT come back");
    return reached;
}

int main(int argc, char **argv) {
    const char *scen = argc > 1 ? argv[1] : "base";
    printf("scenario %s\n", scen);

    io_connect_t held = 0;
    if (strcmp(scen, "two") == 0) {
        // The first connection takes the VMID 1 and keeps it: the work of the
        // second connection runs in the VMID 2.
        if (open_client(&held) != KERN_SUCCESS) { printf("IOServiceOpen failed\n"); return 1; }
        struct rn_uc_info info;
        size_t infoSize = sizeof(info);
        IOConnectCallStructMethod(held, RN_UC_INFO, NULL, 0, &info, &infoSize);
        printf("the first connection holds the VMID %u\n", info.vmid);
    }
    io_connect_t c = 0;
    if (open_client(&c) != KERN_SUCCESS) {
        printf("IOServiceOpen failed (administrator, or boot-arg rednavi_uc_anyone=1)\n");
        return 1;
    }
    memset(&gCaps, 0, sizeof(gCaps));
    size_t capsSize = sizeof(gCaps);
    IOConnectCallStructMethod(c, RN_UC_COMPUTE_CAPS, NULL, 0, &gCaps, &capsSize);

    const uint32_t reached = run(c, strcmp(scen, "two") == 0 ? "base" : scen, "this connection");
    IOServiceClose(c);
    if (held) IOServiceClose(held);
    return reached ? 0 : 2;
}
