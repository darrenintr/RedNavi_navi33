// SPDX-License-Identifier: BSD-3-Clause
// The interrupt of the compute queue on Navi 33.
//
// The driver owns the end-of-pipe interrupt of the compute pipe: the ring of
// the interrupt handler in the GART window, the interrupt enabled in the
// pipe, and, when the platform gives the card an interrupt source, an
// interrupt source attached to the card. The wait for the fence of a
// submission ends on the entries the card writes into that ring. This
// program submits a command buffer of its own, waits for the fence, and
// reports what the interrupt did.
//
// What the numbers mean:
//   interrupts    the interrupts the platform delivered
//   ring_entries  the entries the card wrote into the ring of the interrupt
//                 handler, whoever read them
//   eop           the end-of-pipe interrupts among them
// Entries without an interrupt mean the card raised one and the platform did
// not deliver it. Neither means the card did not raise one.
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>
#include <string.h>

#include "navi33_uc_common.h"

static int readIrqState(io_connect_t c, struct rn_uc_irq_state *out) {
    size_t size = sizeof(*out);
    memset(out, 0, sizeof(*out));
    if (IOConnectCallStructMethod(c, RN_UC_IRQ_STATE, NULL, 0, out, &size) != KERN_SUCCESS) return 0;
    return 1;
}

// Why the owner is where it is, as the driver published it.
static const char *reasonName(unsigned r) {
    switch (r) {
    case 0: return "ready";
    case 1: return "this card is not the Navi 33";
    case 2: return "the boot did not ask for the owner";
    case 3: return "the compute queue is not mapped";
    case 4: return "no page for the ring";
    case 5: return "the platform delivers no interrupt";
    case 6: return "the hardware could not be programmed";
    default: return "unknown";
    }
}

// The step of the setup that was reached.
static const char *stepName(unsigned s) {
    switch (s) {
    case 0: return "stopped";
    case 1: return "mapping the ring";
    case 2: return "looking for an interrupt source";
    case 3: return "programming the hardware";
    case 4: return "done";
    default: return "unknown";
    }
}

static unsigned long long dictNumber(CFDictionaryRef d, CFStringRef key) {
    CFTypeRef v = CFDictionaryGetValue(d, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return 0;
    unsigned long long out = 0;
    CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &out);
    return out;
}

// The telemetry of the owner, read from the property of the probe. It says
// what the driver saw of the interrupt sources of the card, so that a card
// without one is not a mystery.
static void printOwnerProperty(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!svc) {
        printf("the owner: the node of the probe was not found\n");
        return;
    }
    CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, CFSTR("navi33-irq"), kCFAllocatorDefault, 0);
    IOObjectRelease(svc);
    if (!prop) {
        printf("the owner: the driver published no telemetry (the boot did not ask for the owner)\n");
        return;
    }
    if (CFGetTypeID(prop) != CFDictionaryGetTypeID()) {
        CFRelease(prop);
        printf("the owner: the telemetry is not a dictionary\n");
        return;
    }
    CFDictionaryRef d = (CFDictionaryRef)prop;
    printf("the owner: %s, the last step was %s\n",
           reasonName((unsigned)dictNumber(d, CFSTR("reason"))),
           stepName((unsigned)dictNumber(d, CFSTR("step"))));
    printf("the owner: the platform delivers the interrupt: %llu, the source of the card: %llu (type 0x%llx)\n",
           dictNumber(d, CFSTR("platform")), dictNumber(d, CFSTR("source_index")),
           dictNumber(d, CFSTR("source_type")));
    printf("the interrupt types the platform offers for the card:");
    for (int i = 0; i < 8; i++) {
        CFStringRef key = CFStringCreateWithFormat(NULL, NULL, CFSTR("type%d"), i);
        printf(" 0x%llx", dictNumber(d, key));
        CFRelease(key);
    }
    printf("\n");
    printf("the entries the card wrote: %llu, from the GFX block %llu, from the memory controller %llu, "
           "from the command processor %llu, from the rest %llu\n",
           dictNumber(d, CFSTR("entries")), dictNumber(d, CFSTR("cli_gfx")), dictNumber(d, CFSTR("cli_vmc")),
           dictNumber(d, CFSTR("cli_cp")), dictNumber(d, CFSTR("cli_other")));
    printf("the first entry the card wrote:");
    for (int i = 0; i < 8; i++) {
        CFStringRef key = CFStringCreateWithFormat(NULL, NULL, CFSTR("ent%d"), i);
        printf(" 0x%08x", (unsigned)dictNumber(d, key));
        CFRelease(key);
    }
    printf("\n");
    printf("the end-of-pipe buffer of the queue: wptr 0x%x, rptr 0x%x, the first words:",
           (unsigned)dictNumber(d, CFSTR("eop_wptr")), (unsigned)dictNumber(d, CFSTR("eop_rptr")));
    for (int i = 0; i < 8; i++) {
        CFStringRef key = CFStringCreateWithFormat(NULL, NULL, CFSTR("eop_buf%d"), i);
        printf(" 0x%08x", (unsigned)dictNumber(d, key));
        CFRelease(key);
    }
    printf("\n");
    printf("the words after them, where the entry of the queue lands:");
    for (int i = 8; i < 16; i++) {
        CFStringRef key = CFStringCreateWithFormat(NULL, NULL, CFSTR("eop_buf%d"), i);
        printf(" 0x%08x", (unsigned)dictNumber(d, key));
        CFRelease(key);
    }
    printf("\n");
    printf("the end-of-pipe machinery of the queue: armed %llu, the buffer at 0x%llx:0x%llx, "
           "the control register 0x%x, the fetcher 0x%08x, the events 0x%x, "
           "the pipe interrupt 0x%08x\n",
           dictNumber(d, CFSTR("eop_armed")),
           dictNumber(d, CFSTR("eop_base_hi")), dictNumber(d, CFSTR("eop_base_lo")),
           (unsigned)dictNumber(d, CFSTR("eop_control")),
           (unsigned)dictNumber(d, CFSTR("eop_fetch")),
           (unsigned)dictNumber(d, CFSTR("eop_events")),
           (unsigned)dictNumber(d, CFSTR("eop_me_int")));
    printf("the registers of the queue, read again: the buffer at 0x%llx:0x%llx, "
           "the control register 0x%x\n",
           dictNumber(d, CFSTR("eop_hw_base_hi")), dictNumber(d, CFSTR("eop_hw_base_lo")),
           (unsigned)dictNumber(d, CFSTR("eop_hw_control")));
    printf("the last fault of the memory controller: status 0x%x, the address 0x%08x:0x%08x\n",
           (unsigned)dictNumber(d, CFSTR("fault_status")),
           (unsigned)dictNumber(d, CFSTR("fault_addr_hi")),
           (unsigned)dictNumber(d, CFSTR("fault_addr_lo")));
    printf("the times: the last entry at %llu ms, the last wait at %llu ms\n",
           dictNumber(d, CFSTR("entry_ms")), dictNumber(d, CFSTR("wait_ms")));
    CFRelease(prop);
}

int main(void) {
    io_connect_t c;
    if (!navi33OpenClient(&c)) return 1;

    printOwnerProperty();

    struct rn_uc_irq_state before, after;
    if (!readIrqState(c, &before)) {
        printf("RN_UC_IRQ_STATE: the driver did not answer\n");
        return 1;
    }
    printf("the interrupt owner: up %u, the platform delivers it %u\n", before.owner_up, before.msi);
    printf("the ring of the interrupt handler: ih_rb_cntl 0x%08x, me_int_cntl 0x%08x\n",
           before.ih_rb_cntl, before.me_int_cntl);
    printf("before: interrupts %u, ring entries %u, eop %u, last client %u, src %u, ring %u, data0 %u\n",
           before.interrupts, before.ring_entries, before.eop, before.last_client, before.last_src,
           before.last_ring_id, before.last_data0);
    printf("the waits so far: %u, of them %u ended on the interrupt\n", before.waits_total, before.waits_by_irq);
    if (!before.owner_up) {
        printf("the driver does not own the interrupt of the queue\n");
        return 1;
    }

    const int ok = navi33RunOwnBuffer(c);

    if (!readIrqState(c, &after)) {
        printf("RN_UC_IRQ_STATE: the driver did not answer\n");
        return 1;
    }
    printf("after: interrupts %u, ring entries %u, eop %u, last client %u, src %u, ring %u, data0 %u\n",
           after.interrupts, after.ring_entries, after.eop, after.last_client, after.last_src,
           after.last_ring_id, after.last_data0);
    printf("the waits now: %u, of them %u ended on the interrupt\n", after.waits_total, after.waits_by_irq);
    printf("the last wait: reached %u, served by the interrupt %u\n", navi33LastWait.reached,
           navi33LastWait.served_by_irq);

    const int delivered = after.interrupts > before.interrupts;
    const int written = after.ring_entries > before.ring_entries;
    const int pass = ok && navi33LastWait.reached && written && navi33LastWait.served_by_irq;
    if (pass) {
        printf("PASS: the card raised the end-of-pipe interrupt, the driver read the entry out of the "
               "ring of the interrupt handler, and it ended the wait\n");
        if (!delivered)
            printf("note: the platform delivered no interrupt for the card, the wait ended on the entry "
                   "the card wrote\n");
        return 0;
    }
    if (!written) {
        printf("FAIL: the card wrote nothing into the ring of the interrupt handler\n");
    } else if (!navi33LastWait.served_by_irq) {
        printf("FAIL: the card wrote %u entries into the ring, but the wait did not end on them\n",
               after.ring_entries - before.ring_entries);
    } else {
        printf("FAIL: the interrupt ended the wait, but the fence was not reached\n");
    }
    return 1;
}
