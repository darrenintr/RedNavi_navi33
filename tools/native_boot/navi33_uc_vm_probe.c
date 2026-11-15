// The user VM of a connection on the Navi 33, seen from user space: the tree
// the driver built, the entries in it, the fence of the connection and what
// the card says about the fault of the memory.
//
// The program opens the user client (which takes a VMID of its own), maps one
// buffer of host memory into the tree of that VMID at an address of its own,
// builds a compute command buffer in it, submits it and waits for the fence.
// Before and after the work it reads the tree back out of the VRAM
// (RN_UC_VRAM_PEEK), so that the entries the GPU will walk can be compared
// with what the program asked for.
//
//     clang -O1 -mmacosx-version-min=12 -framework IOKit -framework CoreFoundation \
//         tools/native_boot/navi33_uc_vm_probe.c -o build/navi33_uc_vm_probe
//     ./build/navi33_uc_vm_probe [pool-base]
//
// The pool base is the range the VRAM ledger owns for the trees of the user
// VMIDs (0xfdfe000 on this card); the program reads the first tree in it.
//
// What it is for (checkpoint 0.0.92): the work of a connection runs in the
// address space of its own VMID and its fence does not come back. This program
// asks the card where the work went: it clears the latched fault of the
// memory controller before the work, reads it again after, and reads every
// entry of the tree the card had to walk.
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

#define VA 0x10000ull           // where the buffer is mapped in the tree
#define IB_OFFSET 0x000u
#define OUT_OFFSET 0x300u
#define SHADER_OFFSET 0x400u

static io_connect_t gConn;
static uint64_t gFenceVa;                 // the page of the tree that lies in the GART window (the fence page)

// Read up to 64 dwords of VRAM at a byte offset.
static uint32_t peek(uint64_t offset, uint32_t count, uint32_t *out) {
    struct rn_uc_vram_peek in = {offset, count, 0};
    struct rn_uc_vram_peek_result res;
    size_t size = sizeof(res);
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_VRAM_PEEK, &in, sizeof(in), &res, &size);
    if (kr != KERN_SUCCESS) return 0;
    for (uint32_t i = 0; i < count; i++) out[i] = res.v[i];
    return count;
}

// The entries of a table: each one is 64 bits, the offset of the next table
// with the valid bit.
static uint32_t readEntries(uint64_t table, uint64_t *out, uint32_t max) {
    uint32_t done = 0;
    while (done < max) {
        uint32_t chunk = max - done;
        if (chunk > 32) chunk = 32;              // 32 entries are 64 dwords
        uint32_t dw[64];
        if (!peek(table + (uint64_t)done * 8ull, chunk * 2, dw)) break;
        for (uint32_t i = 0; i < chunk; i++)
            out[done + i] = (uint64_t)dw[2 * i] | ((uint64_t)dw[2 * i + 1] << 32);
        done += chunk;
    }
    return done;
}

// What an entry of a page table says: the address of the page and the flags.
static void printPte(const char *what, uint64_t va, uint64_t pte) {
    printf("  %s va 0x%012llx -> pte 0x%016llx (address %llx, flags 0x%02llx, mtype %llu)\n",
           what, (unsigned long long)va, (unsigned long long)pte,
           (unsigned long long)(pte & 0x0000fffffffff000ull),
           (unsigned long long)(pte & 0x7full),
           (unsigned long long)((pte >> 48) & 7ull));
}

// Every page the tree of the VMID holds, read back out of the VRAM.
static uint32_t dumpTree(uint64_t root) {
    uint32_t pages = 0;
    uint64_t e2[512], e1[512], e0[512], pte[512];
    if (!readEntries(root, e2, 512)) { printf("  the root of the tree cannot be read\n"); return 0; }
    for (uint32_t i = 0; i < 512; i++) {
        if (!(e2[i] & 1)) continue;
        const uint64_t pdb1 = e2[i] & 0x0000fffffffff000ull;
        readEntries(pdb1, e1, 512);
        for (uint32_t j = 0; j < 512; j++) {
            if (!(e1[j] & 1)) continue;
            const uint64_t pdb0 = e1[j] & 0x0000fffffffff000ull;
            readEntries(pdb0, e0, 512);
            for (uint32_t k = 0; k < 512; k++) {
                if (!(e0[k] & 1)) continue;
                const uint64_t ptb = e0[k] & 0x0000fffffffff000ull;
                readEntries(ptb, pte, 512);
                for (uint32_t s = 0; s < 512; s++) {
                    if (!(pte[s] & 1)) continue;
                    const uint64_t va = ((((uint64_t)i << 27) | ((uint64_t)j << 18) |
                                         ((uint64_t)k << 9) | s) * 4096ull);
                    if (va >= 0x7fff00000000ull) gFenceVa = va;
                    printPte("page", va, pte[s]);
                    pages++;
                }
            }
        }
    }
    return pages;
}

static void diag(const char *when, uint32_t clear) {
    struct rn_uc_diag_req req = {clear, 0};
    struct rn_uc_diag d;
    size_t size = sizeof(d);
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_DIAG, &req, sizeof(req), &d, &size);
    printf("%s: 0x%x, seq_submitted %u, seq_signaled %u (the fence of the connection), "
           "fault_status 0x%x, fault address 0x%llx\n",
           when, kr, d.seq_submitted, d.seq_signaled, d.fault_status,
           (unsigned long long)d.fault_addr_lo | ((unsigned long long)d.fault_addr_hi << 32));
    if (d.fault_status)
        printf("  cp_stat 0x%x, hqd_rptr %u, hqd_wptr %u, ring_rptr_word %u, ring_wptr_word %u\n",
               d.cp_stat, d.hqd_rptr, d.hqd_wptr, d.ring_rptr_word, d.ring_wptr_word);
}

int main(int argc, char **argv) {
    const uint64_t pool = argc > 1 ? strtoull(argv[1], NULL, 0) : 0xfdfe000ull;

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) { printf("no RedNaviProbe service\n"); return 1; }
    if (IOServiceOpen(svc, mach_task_self(), 0, &gConn) != KERN_SUCCESS) {
        printf("IOServiceOpen failed (administrator, or boot-arg rednavi_uc_anyone=1)\n");
        return 1;
    }

    struct rn_uc_info info;
    memset(&info, 0, sizeof(info));
    size_t infoSize = sizeof(info);
    if (IOConnectCallStructMethod(gConn, RN_UC_INFO, NULL, 0, &info, &infoSize) != KERN_SUCCESS) {
        printf("RN_UC_INFO failed\n");
        return 1;
    }
    printf("this connection: vmid %u, the GART window at 0x%llx (%llu bytes), "
           "the address space from 0x%llx\n",
           info.vmid, (unsigned long long)info.gart_base,
           (unsigned long long)info.gart_bytes, (unsigned long long)info.vm_va_start);

    // The fault of the memory controller is latched: read it and clear it, so
    // that the one this program makes is the one it reads afterwards.
    diag("the fault before the work (and it is cleared)", RN_UC_DIAG_CLEAR_FAULT);

    struct rn_uc_compute_caps caps;
    memset(&caps, 0, sizeof(caps));
    size_t capsSize = sizeof(caps);
    if (IOConnectCallStructMethod(gConn, RN_UC_COMPUTE_CAPS, NULL, 0, &caps, &capsSize) != KERN_SUCCESS) {
        printf("RN_UC_COMPUTE_CAPS failed\n");
        return 1;
    }
    printf("compute state: pgm_lo 0x%08x, pgm_rsrc1 0x%08x, start_x 0x%08x\n",
           caps.pgm_lo, caps.pgm_rsrc1, caps.start_x);

    // One buffer of host memory, mapped into the tree of the VMID of this
    // connection at an address of its own.
    struct rn_uc_bo_create in = {4096, 0, 0};
    struct rn_uc_bo_info bo;
    size_t boSize = sizeof(bo);
    if (IOConnectCallStructMethod(gConn, RN_UC_BO_CREATE, &in, sizeof(in), &bo, &boSize) != KERN_SUCCESS) {
        printf("RN_UC_BO_CREATE failed\n");
        return 1;
    }
    printf("buffer: handle %u, gpu_va 0x%llx (the GART window)\n", bo.handle,
           (unsigned long long)bo.gpu_va);

    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    if (IOConnectMapMemory64(gConn, bo.handle, mach_task_self(), &addr, &len, kIOMapAnywhere) != KERN_SUCCESS) {
        printf("map the buffer into the program failed\n");
        return 1;
    }
    volatile uint32_t *buf = (volatile uint32_t *)(uintptr_t)addr;
    memset((void *)(uintptr_t)addr, 0, (size_t)len);

    struct rn_uc_va_map vm;
    memset(&vm, 0, sizeof(vm));
    vm.handle = bo.handle;
    vm.va = VA;
    vm.offset = 0;
    vm.size = 4096;
    kern_return_t kr = IOConnectCallStructMethod(gConn, RN_UC_VA_MAP, &vm, sizeof(vm), NULL, 0);
    printf("map the buffer into the tree at 0x%llx: 0x%x\n", (unsigned long long)VA, kr);
    if (kr != KERN_SUCCESS) return 1;

    // Every page the tree of this VMID holds. The fence page of the
    // connection belongs in it: the driver maps it there, because the work
    // of the connection runs in this address space.
    const uint64_t root = pool;
    printf("the tree of the VMID (root at 0x%llx):\n", (unsigned long long)root);
    const uint32_t pages = dumpTree(root);
    printf("  %u page(s) in the tree\n", pages);

    // The GART window's own table of the card: one entry of 8 bytes per page of
    // the window, at the offset the VRAM ledger reserved for it. The fence page
    // of the connection lives in that window, so its entry is what the card
    // walks when the command processor writes the fence.
    if (gFenceVa) {
        const uint64_t page = (gFenceVa - 0x7fff00000000ull) / 4096ull;
        uint32_t dw[2];
        printf("  the fence page is the page %llu of the window; its entry in the table of the window:\n",
               (unsigned long long)page);
        if (peek(0xff00000ull + page * 8ull, 2, dw))
            printf("    pte 0x%016llx (address %llx)\n",
                   (unsigned long long)((uint64_t)dw[0] | ((uint64_t)dw[1] << 32)),
                   (unsigned long long)((uint64_t)dw[0] | ((uint64_t)dw[1] << 32)) & 0x0000fffffffff000ull);
        else
            printf("    the table cannot be read\n");
    }

    // The command buffer, in the tree.
    const uint64_t shaderVa = VA + SHADER_OFFSET;
    const uint64_t outVa = VA + OUT_OFFSET;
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

    struct rn_uc_submit sub;
    memset(&sub, 0, sizeof(sub));
    sub.ib_va = VA + IB_OFFSET;
    sub.ib_dwords = n;
    struct rn_uc_submit_result res;
    size_t resSize = sizeof(res);
    kr = IOConnectCallStructMethod(gConn, RN_UC_SUBMIT, &sub, sizeof(sub), &res, &resSize);
    printf("submitted: 0x%x, seq %u\n", kr, res.seq);
    if (kr != KERN_SUCCESS) return 1;

    struct rn_uc_wait_seq w = {res.seq, 3000};
    struct rn_uc_wait_seq_result wres;
    size_t wSize = sizeof(wres);
    kr = IOConnectCallStructMethod(gConn, RN_UC_WAIT_SEQ, &w, sizeof(w), &wres, &wSize);
    printf("wait: 0x%x, reached %u, signaled %u, status %u, served by the interrupt %u\n",
           kr, wres.reached, wres.signaled, wres.status, wres.served_by_irq);

    diag("the fault after the work", 0);

    const uint32_t value = buf[OUT_OFFSET / 4];
    printf("the result the shader stored: 0x%08x (expected 0x600dc0de)\n", value);

    IOServiceClose(gConn);
    return 0;
}
