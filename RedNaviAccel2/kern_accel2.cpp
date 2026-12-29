// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// RedNaviAccel2: second attempt at the M6 accelerator (docs/M6_ACCELERATOR_STUDY.md). RedNaviAccel answers the device client call by call and gets nowhere; this kext
// instead lets the family run: it subclasses IOGraphicsAccelerator2 and does NOT override start(), stop(), free(), requestProbe(), message() or newUserClient(), so the
// family's own code runs them (the slot table says it implements all six). What the family needs from the subclass are its 17 pure virtuals; this file implements them.
//
// It is opt-in: probe() refuses unless boot-arg rednavi_accel2 is set, and then RedNaviAccel (probe score 100) is not used for the card because this one scores 200 in the
// same match category. The value of the boot-arg is the stage:
//   1  every hook is logged and configureDevice() fails, so the family's start() stops at its first call into us and nothing else runs (the safe stage: shows what the
//      family calls, in which order, with which arguments);
//   2  configureDevice() and teardownDevice() succeed (they return bool: the family logs "configureDevice failed" on a returned kIOReturnSuccess, which is 0; the first
//      version declared them IOReturn), populateAccelConfig() succeeds without writing (the size of IOAccelConfig is not known; its first bytes are dumped
//      before and after), and the factories hand out instances of the family's own concrete classes by name when the class exists and is not abstract, else NULL.
// The log is the property rednavi-accel2-log of the PCI device (the provider outlives this object when start() fails, and IOLog is not reliably visible), last 256 lines.
// Clean-room: written from the exported symbol tables and the registry of this Mac, no code of the family or of NullMoth.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOAccelerator.h>
#include "../RedNaviAccel/IOGraphicsAccelerator2.h"
#include "../RedNavi/navi33_vcn_caps_policy.h"
#include "../RedNaviVideo/rn_gva_identity.h"
#include "../RedNavi/navi33_multipipe.h"
#include "../RedNavi/rn_dcn_scanout.h"
#include "../RedNavi/rn_accel_perf_stats.h"
#include "rn_accel2_bringup.h"
#include "rn_accel2_metal_gate.h"
#include "IOAccelEventMachineFast2.h"
#include "IOAccelDisplayMachine.h"
#include "IOAccelDisplayPipe.h"
#include "IOAccelStatistics2.h"
#include "IOAccelClasses.h"
#include "scanout_delta.h"
#include <IOKit/IORangeAllocator.h>
#include "IOAccelTask.h"
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/version.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <stdarg.h>

static_assert(sizeof(IOGraphicsAccelerator2) == 3544, "the family class is 3544 bytes in the registry (docs/M6_ACCEL_ABI.md)");

static IOLock *gLogLock;
static OSArray *gLog;          // private; a copy is published (a collection that is a registry property is frozen)
static uint32_t gStage;

static IOService *gProv;
static IOService *gProbe;   // the probe of the card, where the geometry of the scanout is published when the framebuffer is not ours (checkpoint 0.0.113)
class RedNaviAccel2;
static class RedNaviDisplayMachine *gMachine;   // the display machine the family was given, for the power-on notification
static IOFramebuffer *gFb;    // primary framebuffer (head 0), retained, for found_framebuffer
static IOFramebuffer *gFbs[rn_navi33::multipipe::kMaxPipes];
static uint32_t gFbCount;
static IOLock *gUpLock;
static IOLock *gUsageLock;
static thread_call_t gUsageSyncCall;
static uint64_t gLastUsageKickNs;
static void rnKickUsageSync();
static rn_accel2::BringUpState gBringUp;
static thread_call_t gBringUpCall;
static bool gRegistered;
static void rnMaybeBringUp();
static IOService *gSelf;     // the accelerator, retained, for the delayed registerService()       // the PCI device, set in probe(); it outlives every object of this kext

static void rnRegisterFramebuffer(IOFramebuffer *fb, unsigned int index) {
    if (!fb || index >= rn_navi33::multipipe::kMaxPipes) return;
    if (gUpLock) IOLockLock(gUpLock);
    for (uint32_t i = 0; i < rn_navi33::multipipe::kMaxPipes; i++) {
        if (gFbs[i] == fb) {
            gBringUp.noteHeadRegistered(i);
            if (gUpLock) IOLockUnlock(gUpLock);
            return;
        }
    }
    int slot = -1;
    if (!gFbs[index]) {
        slot = static_cast<int>(index);
    } else {
        for (uint32_t i = 0; i < rn_navi33::multipipe::kMaxPipes; i++) {
            if (!gFbs[i]) { slot = static_cast<int>(i); break; }
        }
    }
    if (slot < 0) {
        if (gUpLock) IOLockUnlock(gUpLock);
        return;
    }
    fb->retain();
    gFbs[slot] = fb;
    gBringUp.noteHeadRegistered(static_cast<uint32_t>(slot));
    uint32_t cnt = 0;
    for (uint32_t i = 0; i < rn_navi33::multipipe::kMaxPipes; i++) {
        if (gFbs[i]) cnt = i + 1u;
    }
    gFbCount = cnt;
    if (!gFb) gFb = gFbs[0] ? gFbs[0] : fb;
    if (gUpLock) IOLockUnlock(gUpLock);
}

// Alignment with the reference driver, switchable without reinstalling: boot-arg rednavi_accel2_exp=<bit mask>. Bit 0: the first megabyte of every GPU address space is reserved (the
// reference treats address 0 as "allocation failed"), bit 1: IOAccelResource2's seven pure virtuals answer instead of returning 0, bit 2: (free), bit 3: the event machine's progress
// checks say "fine" and its timeout returns nothing, bit 4: populateAccelConfig fills the configuration as the reference does, bit 5: IOAccelDisplayPipeCapabilities is published after the
// display bring-up, not in start(). Bit 6: also IOGLBundleName and VRAM,totalMB. Bit 7 (128): publish IOGVA / VideoToolbox VCN 4.0 decode capability properties (opt-in).
static uint32_t accelExp() {
    static uint32_t v = 99u, read = 0;
    if (!read) { read = 1; PE_parse_boot_argn("rednavi_accel2_exp", &v, sizeof(v)); }
    return v;
}

// A line of the log, to IOLog and to the provider's property. Safe from any thread that may sleep.
static void rnNote(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void rnNote(const char *fmt, ...) {
    char line[220];
    va_list ap;
    va_start(ap, fmt);
    int n = 0;
    uint64_t now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    n = snprintf(line, sizeof(line), "[%llu.%03llu] ", ns / 1000000000ULL, (ns / 1000000ULL) % 1000);   // seconds since boot, to order the log against WindowServer's start
    vsnprintf(line + n, sizeof(line) - n, fmt, ap);
    va_end(ap);
    IOLog("RedNaviAccel2: %s\n", line);
    if (!gLog || !gLogLock || !gProv) return;
    OSString *s = OSString::withCString(line);
    if (!s) return;
    IOLockLock(gLogLock);
    if (gLog->getCount() >= 600) gLog->removeObject(0);
    gLog->setObject(s);
    if (OSArray *snapshot = OSArray::withArray(gLog)) {
        gProv->setProperty("rednavi-accel2-log", snapshot);
        snapshot->release();
    }
    IOLockUnlock(gLogLock);
    s->release();
}

// The display machine of the family answers the questions about a head by asking its pipe: with no pipe at
// that index the family dereferences a null pointer (the panic of 2026-11-15 22:02: IOAccelDisplayPipe::isActive()
// with a null pipe, page fault at pipe+0x298). The questions are only asked when there is a pipe, and a machine
// without one is reported as -1.
static bool rnPipePresent(IOAccelDisplayMachine *m) { return m && m->getDisplayPipe(0) != nullptr; }
static int rnFramebufferActive(IOAccelDisplayMachine *m) { return rnPipePresent(m) ? (m->isFramebufferActive(0) ? 1 : 0) : -1; }
static int rnDeferred(IOAccelDisplayMachine *m) { return rnPipePresent(m) ? (m->isDeferred(0) ? 1 : 0) : -1; }

// The words the display bring-up reads: accelerator +0xc78 (bit 0x02 enabled) and +0xcb0 (framebuffer ceiling), machine +0x108 count and +0x10c mode-change nesting,
// pipe +0x282 (WSAA defer flag) and +0x298 (active). Offsets are measured on macOS 15.8.2 (24.6 kernels) from the family's code by a study of another driver: unverified here
// until the log shows them change.
static void rnFlags(const char *when, IOService *acc, IOAccelDisplayMachine *m) {
    const uint8_t *a = reinterpret_cast<const uint8_t *>(acc), *mb = reinterpret_cast<const uint8_t *>(m);
    IOAccelDisplayPipe *p = m ? m->getDisplayPipe(0) : nullptr;
    const uint8_t *pb = reinterpret_cast<const uint8_t *>(p);
    rnNote("flags %s: accel+0xc78 %02x, +0xcb0 %u; machine+0x108 %u, +0x10c %u; pipe+0x282 %02x, +0x298 %02x; active(0) %d", when,
           a[0xc78], *reinterpret_cast<const uint32_t *>(a + 0xcb0), *reinterpret_cast<const uint32_t *>(mb + 0x108), *reinterpret_cast<const uint32_t *>(mb + 0x10c),
           pb ? pb[0x282] : 0xff, pb ? pb[0x298] : 0xff, rnFramebufferActive(m));
}

static void rnDumpWords(const char *what, const void *p, uint32_t bytes) {
    const uint32_t *w = static_cast<const uint32_t *>(p);
    for (uint32_t i = 0; i < bytes / 4; i += 8) {
        char s[96];
        int len = 0;
        for (uint32_t j = i; j < i + 8 && j < bytes / 4; j++) len += snprintf(s + len, sizeof(s) - (size_t)len, "%s%08x", j > i ? " " : "", w[j]);
        rnNote("%s +0x%x: %s", what, i * 4, s);
    }
}

// Stub subclasses of the abstract memory, resource, context and surface classes (generated by tools/accel_vtable.py --header-chain).
#include "stubs.inc"

// The bodies of the methods of the stub classes that the driver writes (the generator writes the declaration and no stub for them, see
// DRIVER_IMPLEMENTED in tools/accel_vtable.py).

// The region of the shape (IOAccelDeviceRegion): the part of the surface that is visible, in device coordinates. The surface of the
// display update is 8192 by 4320 and the display is 1920 by 1080, so the picture that is presented is a part of the surface, and the
// copy of the transaction has to take that part. The head of the structure is copied here when the family gives the region; the
// rectangles of the region follow it, and only the first one is read.
struct rnRegionHead {
    uint32_t num_rects;
    int16_t bounds[4];      // x, y, w, h
    int16_t rect[4];        // the first visible rectangle: x, y, w, h
};
static rn_dcn_scanout::VisibleShape gRegion;

// The memory of a plane. Nothing is allocated: the pixels of the surface are read by the CPU in performTransaction, the GPU never touches
// this memory. The two answer success, because the memory of a plane has to be wired for the transaction end (IOAccelVidMemory::wire
// answered failure, freeToPrepareMapping gave up and transactionEnd returned kIOReturnNoResources; 2026-11-17).
long RedNaviVidMemory::allocPhysical() { static unsigned seen; if (seen++ < 5) rnNote("RedNaviVidMemory::allocPhysical called (answers success, nothing allocated)"); return 1; }
long RedNaviVidMemory::deallocPhysical() { return 1; }

// This helper belongs to RedNavi, not to the family ABI. The final argument of
// initSurfaceBuffer is bytes per element, NOT an ATI format enum: the reference
// resource derives it as 1 << log2(bytes per element) from its format table.
// Only the packed colour modes used by the desktop are supported here.
long RedNaviResource2::initColourBuffer(RedNaviSurface *surface, unsigned short w, unsigned short h, unsigned int bytesPerElement) {
    static unsigned seen;
    if (seen++ < 8) rnNote("RedNaviResource2::initColourBuffer: surface %p, %u by %u, %u bytes per element", (void *)surface, w, h, bytesPerElement);
    const uint32_t pitch = static_cast<uint32_t>(w) * bytesPerElement;
    const uint32_t size = pitch * h;
    return initSurfaceBuffer(surface, w, h, size, pitch, bytesPerElement) ? kIOReturnSuccess : kIOReturnNoMemory;
}

// The surface of the display update. The user space sets its id and its mode (the external method kIOAccelSurfaceSetIDMode), and the family
// then asks the surface for the shape of its planes (IOAccelSurface::update_shape, which the family calls at the end of set_id_mode). The
// reference driver of this Mac (AMDRadeonX4000_AMDAccelSurface) overrides exactly these, and the family has no default for the two pure ones.
// What the family asks of them is written out in full, because the log of the last boot did not show it.
long RedNaviSurface::set_id_mode(unsigned int id, unsigned int mode) {
    const uint8_t *b = reinterpret_cast<const uint8_t *>(this);
    rnNote("RedNaviSurface::set_id_mode(id %u, mode %x): the surface holds mode %x and id %d", id, mode,
           *reinterpret_cast<const uint32_t *>(b + 0x11b0), *reinterpret_cast<const int32_t *>(b + 0x1168));
    long r = IOAccelSurface::set_id_mode(id, mode);
    rnNote("RedNaviSurface::set_id_mode(id %u, mode %x) -> 0x%x", id, mode, (unsigned)r);
    return r;
}
long RedNaviSurface::shapeSurface(unsigned int mask, unsigned short w, unsigned short h) {
    // The planes of the surface are in the family's own field at surface+0x11c0 (thirteen of them). The reference driver walks them and asks
    // each plane's resource for a buffer.
    const uint8_t *b = reinterpret_cast<const uint8_t *>(this);
    const uint32_t mode = *reinterpret_cast<const uint32_t *>(b + 0x11b0);
    // mode is logged in HEX: "24" is windowed 8888 (0x24), not 0x18.
    // The reference's 0x42421c95 lookup is only for planes in mask 0x700
    // (depth/stencil). Its colour planes use window_mode_to_ati_format.
    // Our linear resource needs the byte stride instead of an ATI format.
    const uint32_t depth = mode & 0xf;
    const uint8_t format = depth == 3 ? 2 : (depth == 4 || depth == 10 || depth == 15) ? 4 : 0;
    if (!format || (mask & ~3u)) {
        rnNote("shapeSurface: unsupported packed colour mode 0x%x or plane mask 0x%x", mode, mask);
        return kIOReturnUnsupported;
    }
    rnNote("RedNaviSurface::shapeSurface(mask %x, %u by %u): the surface holds mode %x, id %d, the private mode byte %x, the planes %x, the done %x, the format %x",
           mask, w, h, mode, *reinterpret_cast<const int32_t *>(b + 0x1168), b[0x11b2],
           *reinterpret_cast<const uint32_t *>(b + 0x1190), *reinterpret_cast<const uint32_t *>(b + 0x11a0), format);
    for (unsigned p = 0; p < 13; p++) {
        if (!(mask & (1u << p))) continue;
        IOAccelResource2 *res = reinterpret_cast<IOAccelResource2 *>(*reinterpret_cast<const uint64_t *>(b + 0x11c0 + p * 8));
        if (!res) continue;
        const uint8_t *r = reinterpret_cast<const uint8_t *>(res);
        rnNote("  plane %u: the resource %p, its flags %x, the buffer %llx, %u by %u, the format %x, the memory %p",
               p, (void *)res, r[0xc], *reinterpret_cast<const uint64_t *>(r + 0xc8),
               *reinterpret_cast<const uint16_t *>(r + 0xb0), *reinterpret_cast<const uint16_t *>(r + 0xb2),
               *reinterpret_cast<const uint16_t *>(r + 0xd8), *reinterpret_cast<const void *const *>(r + 0x88));
        // The buffer of the plane is the job of the resource, as the reference driver does it: its shapeSurface calls the shapeSurfaceBuffer
        // of the plane's resource for every plane of the mask (the slot 81 of the resource), and that asks the family for the buffer.
        RedNaviResource2 *rr = OSDynamicCast(RedNaviResource2, res);
        if (!rr) {
            rnNote("  plane %u: the resource %p is not ours (%s)", p, (void *)res, res->getMetaClass()->getClassName());
            continue;
        }
        const long status = rr->initColourBuffer(this, w, h, format);
        if (status != kIOReturnSuccess) return status;
        rnNote("  plane %u: after shapeSurfaceBuffer: the buffer %llx, %u by %u, the format %x, the memory %p, the bytes per pixel %u, the depth %u",
               p, *reinterpret_cast<const uint64_t *>(r + 0xc8), *reinterpret_cast<const uint16_t *>(r + 0xb0),
               *reinterpret_cast<const uint16_t *>(r + 0xb2), *reinterpret_cast<const uint16_t *>(r + 0xd8),
               *reinterpret_cast<const void *const *>(r + 0x88), r[0xac], r[0xad]);
    }
    return 0;
}
long RedNaviSurface::getDirtyBufferBitsFromPrivateModeBits(unsigned long long bits) {
    // As the reference driver does (AMDRadeonX4000_AMDAccelSurface::getDirtyBufferBitsFromPrivateModeBits, 0x2edfb6): the private mode marks
    // the planes that are dirty.
    const uint8_t *b = reinterpret_cast<const uint8_t *>(this);
    const unsigned base = (b[0x11b2] & 0x70) ? 0 : 0x1000;
    const unsigned marked = (bits & 0xf8000000ULL) ? base : 0;
    const unsigned r = (bits & 0x3000000ULL) ? marked + 0x700 : marked;
    static unsigned seen;
    if (seen++ < 8) rnNote("RedNaviSurface::getDirtyBufferBitsFromPrivateModeBits(%llx) -> %x", bits, r);
    return r;
}
void RedNaviSurface::update_shape() { rnNote("RedNaviSurface::update_shape"); IOAccelSurface::update_shape(); }
void RedNaviSurface::prune_buffers() { rnNote("RedNaviSurface::prune_buffers"); IOAccelSurface::prune_buffers(); }
void RedNaviSurface::reset_req_bits() { rnNote("RedNaviSurface::reset_req_bits"); IOAccelSurface::reset_req_bits(); }
long RedNaviSurface::set_scaling(unsigned int a, IOAccelSurfaceScaling *b) { rnNote("RedNaviSurface::set_scaling(%u, %p)", a, (void *)b); return IOAccelSurface::set_scaling(a, b); }
long RedNaviSurface::set_shape(eIOAccelSurfaceShapeBits bits, unsigned int a, IOAccelDeviceRegion *r, unsigned long long b) {
    rnNote("RedNaviSurface::set_shape(%d, %u, %p, %llu)", (int)bits, a, (void *)r, b);
    return IOAccelSurface::set_shape(bits, a, r, b);
}
long RedNaviSurface::set_shape_backing_length_ext(eIOAccelSurfaceShapeBits bits, unsigned int a, unsigned long long b, unsigned int c, unsigned long long d, IOAccelDeviceRegion *e, unsigned long long f) {
    rnNote("RedNaviSurface::set_shape_backing_length_ext(%d, %u, %llu, %u, %llu, %p, %llu)", (int)bits, a, b, c, d, (void *)e, f);
    if (e) {
        const rnRegionHead *r = reinterpret_cast<const rnRegionHead *>(e);
        const int16_t empty[4] {};
        const int16_t *first = r->num_rects ? r->rect : nullptr;
        gRegion.update(r->bounds, first);
        if (!first) first = empty;
        rnNote("  the region: %u rectangle(s), the bounds %d %d %d %d, the first %d %d %d %d", r->num_rects,
               r->bounds[0], r->bounds[1], r->bounds[2], r->bounds[3], first[0], first[1], first[2], first[3]);
    }
    const long status = IOAccelSurface::set_shape_backing_length_ext(bits, a, b, c, d, e, f);
    rnNote("RedNaviSurface::set_shape_backing_length_ext -> 0x%x", (unsigned)status);
    return status;
}
long RedNaviSurface::surface_lock_options(eLockType t, unsigned int a, IOAccelSurfaceInformation *i, unsigned long long b) {
    rnNote("RedNaviSurface::surface_lock_options(%d, %u, %p, %llu)", (int)t, a, (void *)i, b);
    const long status = IOAccelSurface::surface_lock_options(t, a, i, b);
    rnNote("RedNaviSurface::surface_lock_options -> 0x%x", (unsigned)status);
    return status;
}

// The stamps the event machine reads to learn how far the engines got. Two panics fixed the shape of this:
//  - NULL: IOAccelEventMachineFast2::checkGPUProgress read a null base address (the machine's init has to hand it over with setStampBaseAddress);
//  - raw memory from getStampMemory(): IOAccelDevice2::deviceStart + 0x32 read the first word of the returned pointer as a vtable and called slot 4 (OSObject::retain)
//    through it (RDI was the stamp page, RCX = 0, CR2 = 0x20), so getStampMemory() returns an OSObject, in all likelihood an IOMemoryDescriptor that the device maps into
//    its client.
// So: one zeroed 64 KB buffer descriptor (the event machine is initialised for 1000 stamps of 64 bytes, and with 4096 bytes IOAccelDeviceCreateWithAPIProperty in
// user space faulted one page past the mapped memory; the Intel accelerator's 64-byte slots are in docs/logs/intel_device_client_selector2.txt),
// its address for the event machine and the descriptor itself for getStampMemory(). Nothing writes stamps yet, so every channel looks idle.
static uint32_t rnStampSize() {
    uint32_t v = 0x10000;       // rednavi_accel2_stampsize=<hex>: length of the buffer (the experiment: does the fault move with the end?)
    PE_parse_boot_argn("rednavi_accel2_stampsize", &v, sizeof(v));
    return v;
}
static IOBufferMemoryDescriptor *rnStampDesc() {
    static IOBufferMemoryDescriptor *d;
    if (!d) {
        d = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut | kIOMemoryKernelUserShared, rnStampSize(), 0x1000);
        if (d) {
            bzero(d->getBytesNoCopy(), rnStampSize());
            // Experiment knobs: IOAccelDeviceCreateWithAPIProperty scans this memory and falls off its end when it is all zero (the fault is exactly at the end of the
            // mapping, with 4 KB and with 64 KB), so something nonzero is expected in it. rednavi_accel2_stampfill=<hex> fills every 32-bit word, rednavi_accel2_stampslot=<hex>
            // sets the first word of every 64-byte slot (applied after the fill).
            uint32_t *w = static_cast<uint32_t *>(d->getBytesNoCopy());
            uint32_t v = 0;
            if (PE_parse_boot_argn("rednavi_accel2_stampfill", &v, sizeof(v))) for (unsigned i = 0; i < rnStampSize() / 4; i++) w[i] = v;
            if (PE_parse_boot_argn("rednavi_accel2_stampslot", &v, sizeof(v))) for (unsigned i = 0; i < rnStampSize() / 4; i += 16) w[i] = v;
        }
    }
    return d;
}
static void *rnStampPage() {
    IOBufferMemoryDescriptor *d = rnStampDesc();
    return d ? d->getBytesNoCopy() : nullptr;
}

// The event machine: the family's IOAccelEventMachineFast2 implements all but four of its virtuals (the ones that write a stamp or a barrier into the command stream of
// the hardware engine); those four are ours. In this first version they log and do nothing, so the family can build and initialise the object.
class RedNaviEventMachine : public IOAccelEventMachineFast2 {
    OSDeclareDefaultStructors(RedNaviEventMachine)
public:
    bool init(IOGraphicsAccelerator2 *, unsigned int, int) override;
    unsigned int getStampOffset(int) override;
    long writeStamp(int, vendevtCommandRec *, unsigned int) override;
    long prepareBarrier(vendevtBarrierRec *) override;
    long completeBarrier(vendevtBarrierRec *) override;
    long writeBarrierElement(vendevtBarrierRec *, int, unsigned int) override;
    bool checkGPUProgress() override;
    bool checkChannelProgress(int) override;
    void *eventTimeout(int) override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();
};
static_assert(sizeof(RedNaviEventMachine) == 3376, "IOAccelEventMachineFast2 is 3376 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviEventMachine, IOAccelEventMachineFast2)
void RedNaviEventMachine::rnPad0() {} void RedNaviEventMachine::rnPad1() {} void RedNaviEventMachine::rnPad2() {} void RedNaviEventMachine::rnPad3() {}
static volatile uint32_t gLastChannelStamp[64];
static volatile uint64_t gEventStampWrites;
static volatile uint64_t gEventBarriers;

static void rnStoreStampSlot(int ch, unsigned int v) {
    if (ch < 0 || ch >= 1000) return;
    void *page = rnStampPage();
    if (!page) return;
    volatile uint32_t *slot = reinterpret_cast<volatile uint32_t *>(
        static_cast<uint8_t *>(page) + static_cast<size_t>(ch) * 0x40u);
    __atomic_store_n(slot, static_cast<uint32_t>(v), __ATOMIC_RELEASE);
    __atomic_store_n(&gLastChannelStamp[static_cast<unsigned>(ch) & 63u], static_cast<uint32_t>(v), __ATOMIC_RELEASE);
}

// Progress checks (bit 3): the family's own run on an engine that never reports a stamp, and say "GPU stuck";
// with real stamp-page writes above, checkGPUProgress/checkChannelProgress verify the stamp page is live.
bool RedNaviEventMachine::checkGPUProgress() {
    if (accelExp() & 8) return true;
    return rnStampPage() != nullptr ? true : IOAccelEventMachineFast2::checkGPUProgress();
}
bool RedNaviEventMachine::checkChannelProgress(int c) {
    if (accelExp() & 8) return true;
    return (c >= 0 && c < 1000 && rnStampPage() != nullptr) ? true : IOAccelEventMachineFast2::checkChannelProgress(c);
}
void *RedNaviEventMachine::eventTimeout(int c) { return (accelExp() & 8) ? nullptr : IOAccelEventMachineFast2::eventTimeout(c); }
bool RedNaviEventMachine::init(IOGraphicsAccelerator2 *a, unsigned int n, int m) {
    // Experiment knobs (internal EFI boot-args, no reinstall): the arguments the family passes (1000, 1) against what Intel's reply of selector 2 suggests (0x40 at +0x14).
    uint32_t arg = 0;
    // m is the number of stamps the device client lists (the table of selector 2 has that many offsets): the family passes 1, Intel's reply has 64.
    unsigned int n2 = n;
    int m2 = 64;
    if (PE_parse_boot_argn("rednavi_accel2_em_n", &arg, sizeof(arg))) n2 = arg;
    if (PE_parse_boot_argn("rednavi_accel2_em_m", &arg, sizeof(arg))) m2 = static_cast<int>(arg);
    void *st = rnStampPage();
    if (PE_parse_boot_argn("rednavi_accel2_em_early", &arg, sizeof(arg)) && arg && st) setStampBaseAddress(static_cast<volatile unsigned int *>(st));   // before the family's init
    bool ok = IOAccelEventMachineFast2::init(a, n2, m2);
    rnNote("event machine init(%p, %u, %d) asked by the family, called with (%u, %d): family init %s, stamp page %p", (void *)a, n, m, n2, m2, ok ? "true" : "false", st);
    if (ok && st && !(PE_parse_boot_argn("rednavi_accel2_em_early", &arg, sizeof(arg)) && arg)) setStampBaseAddress(static_cast<volatile unsigned int *>(st));
    return ok;
}
// The offset of a channel's stamp in the stamp memory. Intel's subclass overrides this, the family's default leaves the table that selector 2 of the device client returns
// (at 0x5c) all zero: the Intel one holds 63 offsets, 0x40 to 0xfc0 in steps of 0x40 (docs/logs/intel_device_client_selector2.txt), and the framework's IOAccelDeviceCreate
// crashed with ours. Intel's table starts at 0x58 with 0 and goes 0x40, 0x80, ... so the offset is channel * 64 (the first version had (channel + 1) * 64, one slot
// off); 1000 stamps fit in the 64 KB buffer.
unsigned int RedNaviEventMachine::getStampOffset(int channel) {
    return channel >= 0 && channel < 1000 ? static_cast<unsigned int>(channel) * 0x40u : 0u;
}
long RedNaviEventMachine::writeStamp(int ch, vendevtCommandRec *rec, unsigned int v) {
    rnStoreStampSlot(ch, v);
    const uint64_t n = __atomic_add_fetch(&gEventStampWrites, 1ull, __ATOMIC_RELAXED);
    if (n <= 16ull) rnNote("event machine writeStamp(channel %d, %p, %u) #%llu", ch, (void *)rec, v, (unsigned long long)n);
    return 0;
}
long RedNaviEventMachine::prepareBarrier(vendevtBarrierRec *b) {
    const uint64_t n = __atomic_add_fetch(&gEventBarriers, 1ull, __ATOMIC_RELAXED);
    if (n <= 16ull) rnNote("event machine prepareBarrier(%p) #%llu", (void *)b, (unsigned long long)n);
    return 0;
}
long RedNaviEventMachine::completeBarrier(vendevtBarrierRec *b) {
    if (__atomic_load_n(&gEventBarriers, __ATOMIC_RELAXED) <= 16ull) rnNote("event machine completeBarrier(%p)", (void *)b);
    return 0;
}
long RedNaviEventMachine::writeBarrierElement(vendevtBarrierRec *b, int i, unsigned int v) {
    if (i >= 0 && i < 1000) {
        const uint32_t cur = __atomic_load_n(&gLastChannelStamp[static_cast<unsigned>(i) & 63u], __ATOMIC_ACQUIRE);
        if (static_cast<int32_t>(static_cast<uint32_t>(v) - cur) > 0) rnStoreStampSlot(i, v);
    }
    if (__atomic_load_n(&gEventBarriers, __ATOMIC_RELAXED) <= 16ull) rnNote("event machine writeBarrierElement(%p, %d, %u)", (void *)b, i, v);
    return 0;
}

// The display machine (what the family does when a framebuffer changes mode or powers off): all of it is the family's except the two notifications that tell the
// hardware-specific part, which are ours. Logged and answered with true for now.
class RedNaviDisplayMachine : public IOAccelDisplayMachine {
    OSDeclareDefaultStructors(RedNaviDisplayMachine)
public:
    long displayModeWillChange() override;
    long displayModeDidChange() override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();
};
static_assert(sizeof(RedNaviDisplayMachine) == 376, "IOAccelDisplayMachine is 376 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviDisplayMachine, IOAccelDisplayMachine)
void RedNaviDisplayMachine::rnPad0() {} void RedNaviDisplayMachine::rnPad1() {} void RedNaviDisplayMachine::rnPad2() {} void RedNaviDisplayMachine::rnPad3() {}
// The family calls both as bool and panics on false ("display_mode_did_change: driver returns false", IOAccelDisplayMachine.cpp:345, seen 2026-11-04): true is success.
long RedNaviDisplayMachine::displayModeWillChange() { rnNote("display machine displayModeWillChange"); return 1; }
long RedNaviDisplayMachine::displayModeDidChange() {
    rnNote("display machine displayModeDidChange");
    if (gSelf) static_cast<IOGraphicsAccelerator2 *>(gSelf)->enableAccelerator();
    return 1;
}


// The family's display pipe client, as far as it is called from here: only the function the family exports as IOAccelDisplayPipeUserClient2::init(OSDictionary*, task*) (docs/M6_ACCEL_ABI.md). No
// vtable and no metaclass are emitted for this declaration; an instance comes from the family's metaclass by name.
class IOAccelDisplayPipeUserClient2 : public IOUserClient {
public:
    bool init(OSDictionary *, task_t);
};

// The memory behind the framebuffer resource of the display pipe: the live scanout surface the probe brings up (VRAM seen through BAR0), not a new allocation. The family's
// init_framebuffer_resource calls the pipe's initFramebufferResource (virtual) and takes the IOAccelMemory it returns; NULL makes it fail and leaves the pipe inactive
// (measured on the desktop: pipe+0x298 stays 0 and isFramebufferActive(0) is 0). Layout, from the family's IOAccelVidMemory::init (+0x40 total length, +0xc8 and +0xc0 zeroed
// there) and from a study of another driver (+0xc8 holds the physical address): measured by the dumps this class logs, unverified until they agree.
class RedNaviScanoutMemory : public IOAccelVidMemory {
    OSDeclareDefaultStructors(RedNaviScanoutMemory)
public:
    long getPhysicalSegment(unsigned long long offset, unsigned long long *length) override;
    long allocPhysical() override;
    long deallocPhysical() override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();
};
static_assert(sizeof(RedNaviScanoutMemory) == 272, "IOAccelVidMemory is 272 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviScanoutMemory, IOAccelVidMemory)
void RedNaviScanoutMemory::rnPad0() {} void RedNaviScanoutMemory::rnPad1() {} void RedNaviScanoutMemory::rnPad2() {} void RedNaviScanoutMemory::rnPad3() {}
long RedNaviScanoutMemory::getPhysicalSegment(unsigned long long offset, unsigned long long *length) {
    uint8_t *b = reinterpret_cast<uint8_t *>(this);
    uint64_t total = *reinterpret_cast<uint64_t *>(b + 0x40), phys = *reinterpret_cast<uint64_t *>(b + 0xc8);
    if (offset >= total) { if (length) *length = 0; return 0; }
    if (length) *length = total - offset;
    return static_cast<long>(phys + offset);
}
long RedNaviScanoutMemory::allocPhysical() { return 1; }     // nothing to allocate: the surface exists
long RedNaviScanoutMemory::deallocPhysical() { return 1; }   // and is not ours to free

// The family's IOAccelSysMemory is declared abstract (its allocator answers nothing, "newSysMemory ... -> 0 (abstract)" in the log), so IOAccelSysMemory::withMemoryDescriptor, which the
// transaction end uses to wrap the IOSurface of a plane, got no object and answered kIOReturnNoMemory (0xe00002bd). The shipped AMD class overrides only init and free; this one
// overrides nothing, the family's implementations do the work.
class RedNaviSysMemory : public IOAccelSysMemory {
    OSDeclareDefaultStructors(RedNaviSysMemory)
public:
    virtual void rnPadS0(); virtual void rnPadS1(); virtual void rnPadS2(); virtual void rnPadS3();
};
static_assert(sizeof(RedNaviSysMemory) == 408, "IOAccelSysMemory is 408 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviSysMemory, IOAccelSysMemory)
void RedNaviSysMemory::rnPadS0() {} void RedNaviSysMemory::rnPadS1() {} void RedNaviSysMemory::rnPadS2() {} void RedNaviSysMemory::rnPadS3() {}

// IOAccelResource2's seven pure virtuals. They answer from the resource's fields as the reference driver reads them (offsets: +0x88 the resource's memory, +0xae the base level, +0xb8 and
// +0xc0 the two pitches, +0xd0 the size; the fields of the memory are the ones RedNaviScanoutMemory fills). Without bit 1 of rednavi_accel2_exp they return 0 as the stubs did.
long RedNaviResource2::rebuildPagingBuffer() { return 0; }
long RedNaviResource2::getLevelOffset(unsigned char a0, unsigned char a1, int *a2) {
    if (!(accelExp() & 2)) return 0;
    const uint8_t *r = reinterpret_cast<const uint8_t *>(this);
    if (a2) { const uint8_t base = r[0xae]; *a2 = static_cast<int>(*reinterpret_cast<const uint32_t *>(r + 0xb8) >> (a1 >= base ? a1 - base : 0)); }
    return static_cast<long>(static_cast<uint64_t>(a0) * *reinterpret_cast<const uint64_t *>(r + 0xd0));
}
long RedNaviResource2::getBackingLevelOffset(unsigned char a0, unsigned char a1, int *a2) {
    if (!(accelExp() & 2)) return 0;
    const uint8_t *r = reinterpret_cast<const uint8_t *>(this);
    if (a2) { const uint8_t base = r[0xae]; *a2 = static_cast<int>(*reinterpret_cast<const uint32_t *>(r + 0xc0) >> (a1 >= base ? a1 - base : 0)); }
    return static_cast<long>(static_cast<uint64_t>(a0) * *reinterpret_cast<const uint64_t *>(r + 0xd0));
}
long RedNaviResource2::calculateIOSurfaceDeviceCacheVRAMBytes(unsigned long long *a0, unsigned long long *a1) {
    if (!(accelExp() & 2)) return 0;
    const uint64_t size = *reinterpret_cast<const uint64_t *>(reinterpret_cast<const uint8_t *>(this) + 0xd0);
    if (a0) *a0 = size;
    if (a1) *a1 = 1;
    return static_cast<long>(size);
}
long RedNaviResource2::addToAperture() {
    if (!(accelExp() & 2)) return 0;
    const uint8_t *vm = *reinterpret_cast<uint8_t *const *>(reinterpret_cast<const uint8_t *>(this) + 0x88);
    return vm && *reinterpret_cast<const uint64_t *>(vm + 0xc8) != 0 && *reinterpret_cast<const uint64_t *>(vm + 0x40) != 0 ? 1 : 0;
}
long RedNaviResource2::removeFromAperture() { return 0; }
long RedNaviResource2::getApertureMemoryDescriptor(unsigned long long *) { return 0; }

// The memory map's three pure virtuals. A map of the scanout memory reports success without writing a page table entry: the display engine reads the surface at its physical
// address, not through the GPU's page tables (which this driver does not drive from the family). IOAccelResource2::prepare() needs commitIntoGPUPageTable to say true (the
// stub's 0 made it fail, so the pipe's active byte was never set). Every other map keeps the old answer, false. Which maps are the scanout's is found by looking for one of
// the scanout memories among the words of the map object (the offset of the memory pointer is logged once).
// A ring: WindowServer's display set-up rebuilds the pipe (and with it the scanout memory) on every display change, 35 times in 10 minutes; a table that stopped taking new entries after 8
// left the later scanout maps unrecognised, the pipe never became active again and transactionEnd answered NotReady.
static const unsigned kScanoutRing = 64;
static RedNaviScanoutMemory *gScanout[kScanoutRing];
static unsigned gScanoutCount, gScanoutNext;
static bool isScanoutMap(const void *map, unsigned *at) {
    const uint64_t *w = static_cast<const uint64_t *>(map);
    for (unsigned i = 2; i < 35; i++)
        for (unsigned k = 0; k < gScanoutCount; k++)
            if (w[i] == reinterpret_cast<uint64_t>(gScanout[k])) { if (at) *at = i * 8; return true; }
    return false;
}
long RedNaviMemoryMap::commitIntoGPUPageTable() {
    unsigned at = 0;
    bool sc = isScanoutMap(this, &at);
    const uint64_t *w = reinterpret_cast<const uint64_t *>(this);
    static unsigned said;
    if (said++ < 40) rnNote("MemoryMap::commitIntoGPUPageTable(%p): %s (memory at +0x%x, task %llx, gpu address word +0x98 %llx)", (void *)this, sc ? "scanout, true" : "other map, true", at, w[18], w[19]);
    // Every map says true: the transaction end prepares the map of each plane's surface, and a false from here made IOAccelMemoryMap::prepare() fail, IOAccelGraphicsAccelerator2::
    // freeWaitToPrepareVidMap give up and transactionEnd answer kIOReturnNoResources (0xe00002be). Nothing here writes a GPU page table; the surfaces are read by the CPU copy of performTransaction.
    return 1;
}
long RedNaviMemoryMap::updateGPUPageTable() {
    bool sc = isScanoutMap(this, nullptr);
    static unsigned said;
    if (said++ < 40) rnNote("MemoryMap::updateGPUPageTable(%p): %s", (void *)this, sc ? "scanout, true" : "other map, true");
    return 1;
}
long RedNaviMemoryMap::releaseFromGPUPageTable() {
    static unsigned said;
    if (said++ < 40) rnNote("MemoryMap::releaseFromGPUPageTable(%p)", (void *)this);
    return 0;
}

// What the transaction object and the kernel's IOSurface offer, declared by their exported (non-virtual) functions: the planes of a transaction hold a surface or a resource
// per (plane, layer); neither class has a header here. Return types are not in the symbol names: these are the natural ones (unverified until the log shows sane values).
class IOAccelDisplayPipeTransaction2 : public OSObject {
public:
    void *getPlaneIOSurface(unsigned int plane, unsigned int layer) const;
    void *getPlaneResource(unsigned int plane, unsigned int layer) const;
    unsigned int getTransactionID() const;
    unsigned int getTransactionDirtyBits() const;
    unsigned int getTransactionOptions() const;
};
class IOSurface : public OSObject {
public:
    unsigned int getWidth() const;
    unsigned int getHeight() const;
    unsigned int getBytesPerRow() const;
    unsigned int getPixelFormat() const;
    unsigned int getSurfaceID() const;
    unsigned int getUnlockSeed() const;
    IOMemoryDescriptor *getMemoryDescriptor() const;
};

// The graphics device control object of the card. Every graphics driver publishes a subclass of AppleGraphicsDeviceControl (Intel's is IntelFBClientControl) attached to its PCI
// device; Apple's AppleGraphicsDevicePolicy then attaches under it, and the window server asks it two things when it starts (or restarts): who the vendor is (command 1) and which
// framebuffers the GPU drives (command 0x980), building one display pipe per answer. On this desktop no such object exists (debug-gpus has "agdp" 0, no AppleGraphicsDevicePolicy
// node), the window server composes in software ("Unsupported sw composite destination") and sends the display nothing. The layout is that of macOS 15.8.2 from the exported symbols
// (the pure virtual is the variant with IOExternalMethodArguments, slot 266; the one with AGDCClientState_t, slot 267, is the base's; size 0x110) and from a study of another
// driver for the two answers, which are packed structures described below. Unverified on hardware until WindowServer's requests show in the log.
class AGDCClientState_t;
class AppleGraphicsDeviceControl : public IOService {
    OSDeclareAbstractStructors(AppleGraphicsDeviceControl)
public:
    uint8_t rn_pad_AppleGraphicsDeviceControl[272 - sizeof(IOService)];
    // The base overrides these five IOService virtuals (exported symbols): declared so that a subclass's vtable points at them and not at IOService's.
    bool start(IOService *) APPLE_KEXT_OVERRIDE;
    void stop(IOService *) APPLE_KEXT_OVERRIDE;
    IOReturn message(UInt32, IOService *, void *) APPLE_KEXT_OVERRIDE;
    bool terminate(IOOptionBits = 0) APPLE_KEXT_OVERRIDE;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) APPLE_KEXT_OVERRIDE;
    virtual IOReturn vendor_doDeviceAttribute(unsigned int, unsigned long *, unsigned long, unsigned long *, unsigned long *, IOExternalMethodArguments *) = 0;   // slot 266
    virtual IOReturn vendor_doDeviceAttribute(unsigned int, unsigned long *, unsigned long, unsigned long *, unsigned long *, AGDCClientState_t *);   // slot 267
    virtual void _RESERVEDAppleGraphicsDeviceControl0();   // slot 268
    virtual void _RESERVEDAppleGraphicsDeviceControl1();
    virtual void _RESERVEDAppleGraphicsDeviceControl2();
    virtual void _RESERVEDAppleGraphicsDeviceControl3();
    virtual void _RESERVEDAppleGraphicsDeviceControl4();
    virtual void _RESERVEDAppleGraphicsDeviceControl5();
    virtual void _RESERVEDAppleGraphicsDeviceControl6();
    virtual void _RESERVEDAppleGraphicsDeviceControl7();   // slot 275
};
static_assert(sizeof(IOService) < 272, "AppleGraphicsDeviceControl is 272 bytes in the registry");
class RedNaviGraphicsControl : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(RedNaviGraphicsControl)
public:
    IOReturn vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize, unsigned long *out, unsigned long *outSize, IOExternalMethodArguments *args) override;
};
static_assert(sizeof(RedNaviGraphicsControl) == 272, "the subclass adds no members");
OSDefineMetaClassAndStructors(RedNaviGraphicsControl, AppleGraphicsDeviceControl)
static IOService *gControlPCI;          // the PCI device the control object is attached to
static unsigned gControlCalls;
struct RNModeTiming {                    // struct rn_mode of RedNavi/edid.h (the probe publishes it as "fb-timing"); same layout, 28 bytes
    uint32_t pclk_khz;
    uint16_t hactive, hfp, hsync, hbp, htotal;
    uint16_t vactive, vfp, vsync, vbp, vtotal;
    uint8_t hsync_pos, vsync_pos, preferred, vic;
    uint16_t refresh_hz;
};

// The probe of the card (checkpoint 0.0.113). The geometry of the scanout is published by the probe. On the 7800 XT the framebuffer is ours and its provider is the probe, so the property is
// read there; on this machine the framebuffer is the system's own and its provider is the PCI device, so the probe is looked for among the children of the PCI device instead.
static IOService *rnProbeServiceQuiet() {
    IOService *cached = __atomic_load_n(&gProbe, __ATOMIC_ACQUIRE);
    if (cached) return cached;
    if (!gProv) return nullptr;
    OSIterator *it = gProv->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IOService *found = nullptr;
    while (OSObject *entry = it->getNextObject()) {
        IOService *s = OSDynamicCast(IOService, entry);
        if (!s) continue;
        const char *name = s->getName();
        if (name && strcmp(name, "RedNaviProbe") == 0) { found = s; break; }
    }
    it->release();
    if (found) __atomic_store_n(&gProbe, found, __ATOMIC_RELEASE);
    return found;
}

static IOService *rnProbeService() {
    if (IOService *found = rnProbeServiceQuiet()) return found;
    if (gProv) rnNote("no RedNaviProbe among the children of the PCI device %p", (void *)gProv);
    return nullptr;
}

static uint32_t rnReadPciDeviceId(IOService *provider) {
    if (!provider) return 0u;
    OSObject *prop = provider->copyProperty("device-id");
    if (!prop) return 0u;
    uint32_t pciId = 0u;
    if (OSData *data = OSDynamicCast(OSData, prop)) {
        const unsigned len = data->getLength();
        const uint8_t *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
        if (bytes && len >= 2u) {
            pciId = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8);
        }
    } else if (OSNumber *num = OSDynamicCast(OSNumber, prop)) {
        pciId = num->unsigned32BitValue();
    }
    prop->release();
    return pciId;
}

static rn_accel2::MetalGateDecision rnCheckNavi33MetalGate(IOService *provider, IOService *knownProbe, bool inProbe) {
    rn_accel2::MetalGateInput in {};
    in.pciDeviceId = rnReadPciDeviceId(provider);
    uint32_t p4 = 0, ladder33 = 0, allowUnready = 0;
    PE_parse_boot_argn("rednavi_navi33_unsafe_p4", &p4, sizeof(p4));
    PE_parse_boot_argn("rednavi_ladder33", &ladder33, sizeof(ladder33));
    PE_parse_boot_argn("rednavi_accel2_allow_unready", &allowUnready, sizeof(allowUnready));
    in.p4BootArg = (p4 == 1u);
    in.ladder33BootArg = (ladder33 != 0u);
    in.allowUnready = (allowUnready == 1u);
    in.inProbe = inProbe;

    IOService *probeSvc = knownProbe;
    bool ownedProbe = false;
    if (!probeSvc && rn_accel2::isNavi33Gated(in) && !in.allowUnready &&
        !(in.ladder33BootArg && !in.p4BootArg)) {
        if (provider && provider == gProv) probeSvc = rnProbeServiceQuiet();
        if (!probeSvc) {
            OSDictionary *match = IOService::serviceMatching("RedNaviProbe");
            probeSvc = match ? IOService::copyMatchingService(match) : nullptr;
            if (match) match->release();
            ownedProbe = (probeSvc != nullptr);
        }
    }
    in.probePresent = (probeSvc != nullptr);
    if (probeSvc) {
        if (OSObject *compObj = probeSvc->copyProperty("navi33-native-compute")) {
            if (OSDictionary *dict = OSDynamicCast(OSDictionary, compObj)) {
                in.computeDictPresent = true;
                if (OSNumber *vn = OSDynamicCast(OSNumber, dict->getObject("verified")))
                    in.verified = vn->unsigned32BitValue();
                if (OSNumber *en = OSDynamicCast(OSNumber, dict->getObject("may_expose_queue")))
                    in.mayExposeQueue = en->unsigned32BitValue();
            }
            compObj->release();
        }
    }
    if (ownedProbe) probeSvc->release();
    return rn_accel2::evaluateNavi33MetalGate(in);
}

static void rnRecordMetalGateBlocked(IOService *provider, IOService *accel, const char *where,
                                     rn_accel2::MetalGateDecision decision) {
    const char *reason = rn_accel2::metalGateReason(decision);
    IOLog("RedNaviAccel2: fail-closed in %s: %s (staying off Metal/IOAccelerator; use rednavi_accel2_allow_unready=1 only for diagnostics)\n",
          where, reason);
    if (gProv && gLogLock && gLog) rnNote("fail-closed in %s: %s", where, reason);
    if (provider) {
        if (OSString *s = OSString::withCString(reason)) {
            provider->setProperty("rednavi-accel2-gate-blocked", s);
            s->release();
        }
    }
    if (accel) {
        accel->removeProperty("MetalPluginName");
        accel->removeProperty("MetalPluginClassName");
        accel->setProperty("RedNaviMetalGate", 0ULL, 32);
        if (OSString *s = OSString::withCString(reason)) {
            accel->setProperty("rednavi-accel2-gate-blocked", s);
            s->release();
        }
    }
}

// Performance statistics subclass for macOS Activity Monitor (GPU History) and SafeEjectGPU.
// Calls IOAccelStatistics2::writePerformanceStats first, then populates standard AMD/IOAccelerator
// telemetry keys from RedNaviProbe's non-blocking "rednavi-accel-perf-stats" platform function.
static void rnSetStatU32(OSDictionary *dict, const char *key, uint32_t value) {
    if (OSNumber *n = OSNumber::withNumber(static_cast<uint64_t>(value), 32)) {
        dict->setObject(key, n);
        n->release();
    }
}

static void rnSetStatU64(OSDictionary *dict, const char *key, uint64_t value) {
    if (OSNumber *n = OSNumber::withNumber(value, 64)) {
        dict->setObject(key, n);
        n->release();
    }
}

// Lightweight IOAccelSubmitter2 child published per active GPU client PID so SafeEjectGPU's
// apps_under_service (and macOS Activity Monitor's "% GPU" and "GPU Time" columns) see real
// per-process accumulatedGPUTime and lastSubmittedTime from RedNaviProbe's FIFO submit/EOP tracker.
class RedNaviUsageSubmitter : public IOAccelSubmitter2 {
    OSDeclareDefaultStructors(RedNaviUsageSubmitter)
public:
    int32_t ownerPid {0};
    OSNumber *accNum {nullptr};
    OSNumber *lastNum {nullptr};
    OSNumber *vramNum {nullptr};
    OSNumber *vcnNum {nullptr};
    OSNumber *sdmaNum {nullptr};
    OSNumber *gfxNum {nullptr};
    uint64_t lastSeenNs {0};
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    void free() APPLE_KEXT_OVERRIDE;
    long getOwningTask() const override;
    long getGPUTask() const override;
    long getOwningTaskPid() const override;
    long affectedByHardwareReset(bool, unsigned int) override;
    long shouldHardwareCommandNooped() override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();

    bool initForCreator(int32_t pid, const char *creator) {
        if (!IOUserClient::init()) return false;
        ownerPid = pid;
        accNum = OSNumber::withNumber(0ULL, 64);
        lastNum = OSNumber::withNumber(0ULL, 64);
        vramNum = OSNumber::withNumber(0ULL, 64);
        vcnNum = OSNumber::withNumber(0ULL, 64);
        sdmaNum = OSNumber::withNumber(0ULL, 64);
        gfxNum = OSNumber::withNumber(0ULL, 64);
        if (!accNum || !lastNum || !vramNum || !vcnNum || !sdmaNum || !gfxNum) return false;
        setProperty("IOUserClientCreator", creator);
        setProperty("accumulatedGPUTime", accNum);
        setProperty("lastSubmittedTime", lastNum);
        setProperty("vramUsedBytes", vramNum);
        setProperty("vcnSubmits", vcnNum);
        setProperty("sdmaSubmits", sdmaNum);
        setProperty("gfxSubmits", gfxNum);
        return true;
    }
    void updateMetrics(uint64_t accNs, uint64_t lastAbs, uint64_t vramBytes,
                       uint64_t gfxSub, uint64_t vcnSub, uint64_t sdmaSub, uint64_t nowNs) {
        if (accNum) accNum->setValue(accNs);
        if (lastNum) lastNum->setValue(lastAbs);
        if (vramNum) vramNum->setValue(vramBytes);
        if (gfxNum) gfxNum->setValue(gfxSub);
        if (vcnNum) vcnNum->setValue(vcnSub);
        if (sdmaNum) sdmaNum->setValue(sdmaSub);
        lastSeenNs = nowNs;
    }
};
static_assert(sizeof(IOAccelSubmitter2) == 1384, "IOAccelSubmitter2 is 1384 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviUsageSubmitter, IOAccelSubmitter2)
bool RedNaviUsageSubmitter::start(IOService *provider) { return IOUserClient::start(provider); }
void RedNaviUsageSubmitter::stop(IOService *provider) { IOUserClient::stop(provider); }
void RedNaviUsageSubmitter::free() {
    if (accNum) { accNum->release(); accNum = nullptr; }
    if (lastNum) { lastNum->release(); lastNum = nullptr; }
    if (vramNum) { vramNum->release(); vramNum = nullptr; }
    if (vcnNum) { vcnNum->release(); vcnNum = nullptr; }
    if (sdmaNum) { sdmaNum->release(); sdmaNum = nullptr; }
    if (gfxNum) { gfxNum->release(); gfxNum = nullptr; }
    IOUserClient::free();
}
long RedNaviUsageSubmitter::getOwningTask() const { return 0; }
long RedNaviUsageSubmitter::getGPUTask() const { return 0; }
long RedNaviUsageSubmitter::getOwningTaskPid() const { return ownerPid; }
long RedNaviUsageSubmitter::affectedByHardwareReset(bool, unsigned int) { return 0; }
long RedNaviUsageSubmitter::shouldHardwareCommandNooped() { return 0; }
void RedNaviUsageSubmitter::rnPad0() {} void RedNaviUsageSubmitter::rnPad1() {} void RedNaviUsageSubmitter::rnPad2() {} void RedNaviUsageSubmitter::rnPad3() {}

static RedNaviUsageSubmitter *gUsageNodes[rn_accel_stats::kMaxPidUsageEntries];

static void rnSyncUsageNodes(thread_call_param_t, thread_call_param_t) {
    uint32_t procStatsArg = 1;
    PE_parse_boot_argn("rednavi_accel2_proc_stats", &procStatsArg, sizeof(procStatsArg));
    if (!procStatsArg || !gSelf || !gUsageLock) return;
    IOService *probe = rnProbeServiceQuiet();
    if (!probe) return;

    auto *snapV2 = static_cast<rn_accel_stats::ClientUsageSnapshotV2 *>(
        IOMalloc(sizeof(rn_accel_stats::ClientUsageSnapshotV2)));
    if (!snapV2) return;
    memset(snapV2, 0, sizeof(*snapV2));
    snapV2->abiVersion = rn_accel_stats::kUsageAbiVersionV2;
    snapV2->structSize = sizeof(*snapV2);
    IOReturn rc = probe->callPlatformFunction("rednavi-accel-client-usage", false, snapV2, nullptr, nullptr, nullptr);
    if (rc != kIOReturnSuccess || snapV2->abiVersion != rn_accel_stats::kUsageAbiVersionV2 ||
        snapV2->structSize != sizeof(*snapV2)) {
        // Fallback to v1 probe ABI if running against an older RedNaviNavi33P4.kext.
        auto *snapV1 = static_cast<rn_accel_stats::ClientUsageSnapshot *>(
            IOMalloc(sizeof(rn_accel_stats::ClientUsageSnapshot)));
        if (!snapV1) { IOFree(snapV2, sizeof(*snapV2)); return; }
        memset(snapV1, 0, sizeof(*snapV1));
        snapV1->abiVersion = rn_accel_stats::kUsageAbiVersion;
        snapV1->structSize = sizeof(*snapV1);
        rc = probe->callPlatformFunction("rednavi-accel-client-usage", false, snapV1, nullptr, nullptr, nullptr);
        if (rc != kIOReturnSuccess || snapV1->abiVersion != rn_accel_stats::kUsageAbiVersion ||
            snapV1->structSize != sizeof(*snapV1)) {
            IOFree(snapV1, sizeof(*snapV1));
            IOFree(snapV2, sizeof(*snapV2));
            return;
        }
        snapV2->count = snapV1->count <= rn_accel_stats::kMaxPidUsageEntries ? snapV1->count : rn_accel_stats::kMaxPidUsageEntries;
        for (uint32_t i = 0; i < snapV2->count; i++) {
            snapV2->entries[i].pid = snapV1->entries[i].pid;
            snapV2->entries[i].activeSubmits = snapV1->entries[i].activeSubmits;
            snapV2->entries[i].accumulatedGPUTimeNs = snapV1->entries[i].accumulatedGPUTimeNs;
            snapV2->entries[i].lastSubmittedAbs = snapV1->entries[i].lastSubmittedAbs;
            rn_accel_stats::copyCreatorStr(snapV2->entries[i].creator, snapV1->entries[i].creator);
        }
        IOFree(snapV1, sizeof(*snapV1));
    }

    uint64_t nowAbs = 0, nowNs = 0;
    clock_get_uptime(&nowAbs);
    absolutetime_to_nanoseconds(nowAbs, &nowNs);

    IOLockLock(gUsageLock);
    const uint32_t count = snapV2->count <= rn_accel_stats::kMaxPidUsageEntries ? snapV2->count : rn_accel_stats::kMaxPidUsageEntries;
    for (uint32_t i = 0; i < count; i++) {
        const rn_accel_stats::PidUsageEntryV2 &e = snapV2->entries[i];
        if (e.pid <= 0 || e.creator[0] == '\0') continue;
        RedNaviUsageSubmitter *node = nullptr;
        int freeSlot = -1;
        for (uint32_t s = 0; s < rn_accel_stats::kMaxPidUsageEntries; s++) {
            if (gUsageNodes[s]) {
                if (gUsageNodes[s]->ownerPid == e.pid) { node = gUsageNodes[s]; break; }
            } else if (freeSlot < 0) {
                freeSlot = static_cast<int>(s);
            }
        }
        if (!node && freeSlot >= 0) {
            RedNaviUsageSubmitter *u = OSTypeAlloc(RedNaviUsageSubmitter);
            if (u) {
                if (u->initForCreator(e.pid, e.creator) && u->attach(gSelf)) {
                    gUsageNodes[freeSlot] = u;
                    node = u;
                } else {
                    u->release();
                }
            }
        }
        if (node) {
            node->updateMetrics(e.accumulatedGPUTimeNs, e.lastSubmittedAbs, e.vramBytes,
                                e.gfxSubmits, e.vcnSubmits, e.sdmaSubmits, nowNs);
        }
    }
    // Detach entries no longer in the probe's snapshot after 30 s so terminated processes don't linger.
    for (uint32_t s = 0; s < rn_accel_stats::kMaxPidUsageEntries; s++) {
        RedNaviUsageSubmitter *u = gUsageNodes[s];
        if (!u) continue;
        if (nowNs > u->lastSeenNs && (nowNs - u->lastSeenNs) > 30000000000ULL) {
            gUsageNodes[s] = nullptr;
            u->detach(gSelf);
            u->release();
        }
    }
    IOLockUnlock(gUsageLock);
    IOFree(snapV2, sizeof(*snapV2));
}

static void rnKickUsageSync() {
    if (!gUsageSyncCall || !gSelf) return;
    uint64_t nowAbs = 0, nowNs = 0;
    clock_get_uptime(&nowAbs);
    absolutetime_to_nanoseconds(nowAbs, &nowNs);
    uint64_t prev = __atomic_load_n(&gLastUsageKickNs, __ATOMIC_RELAXED);
    if (nowNs > prev && (nowNs - prev) < 400000000ULL) return;
    if (__atomic_compare_exchange_n(&gLastUsageKickNs, &prev, nowNs, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        thread_call_enter(gUsageSyncCall);
    }
}

class RedNaviStatistics2 : public IOAccelStatistics2 {
    OSDeclareDefaultStructors(RedNaviStatistics2)
public:
    void writePerformanceStats(OSDictionary *dict, bool reset) override;
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3();
};
static_assert(sizeof(RedNaviStatistics2) == 104, "IOAccelStatistics2 is 104 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviStatistics2, IOAccelStatistics2)
void RedNaviStatistics2::rnPad0() {} void RedNaviStatistics2::rnPad1() {} void RedNaviStatistics2::rnPad2() {} void RedNaviStatistics2::rnPad3() {}

void RedNaviStatistics2::writePerformanceStats(OSDictionary *dict, bool reset) {
    IOAccelStatistics2::writePerformanceStats(dict, reset);
    if (!dict) return;
    IOService *probe = rnProbeServiceQuiet();
    if (!probe) return;
    rn_accel_stats::SnapshotV2 snap{};
    bool ok = (probe->callPlatformFunction("rednavi-accel-perf-stats", false, &snap, nullptr, nullptr, nullptr) == kIOReturnSuccess &&
               snap.abiVersion == rn_accel_stats::kAbiVersionV2 && snap.structSize == sizeof(snap));
    if (!ok) {
        rn_accel_stats::Snapshot v1{};
        if (probe->callPlatformFunction("rednavi-accel-perf-stats", false, &v1, nullptr, nullptr, nullptr) != kIOReturnSuccess)
            return;
        if (v1.abiVersion != rn_accel_stats::kAbiVersion || v1.structSize != sizeof(v1))
            return;
        snap.flags = v1.flags;
        snap.deviceUtilPct = v1.deviceUtilPct;
        snap.coreClockMhz = v1.coreClockMhz;
        snap.memClockMhz = v1.memClockMhz;
        snap.tempEdgeC = v1.tempEdgeC;
        snap.tempHotspotC = v1.tempHotspotC;
        snap.totalPowerW = v1.totalPowerW;
        snap.fanRpm = v1.fanRpm;
        snap.fanPct = v1.fanPct;
        snap.vramTotalBytes = v1.vramTotalBytes;
        snap.vramUsedBytes = v1.vramUsedBytes;
        snap.vramFreeBytes = v1.vramFreeBytes;
    }
    if (snap.flags & rn_accel_stats::kFlagUtilValid) {
        rnSetStatU32(dict, "Device Utilization %", snap.deviceUtilPct);
        rnSetStatU32(dict, "GPU Activity(%)", snap.deviceUtilPct);
    }
    if (snap.flags & rn_accel_stats::kFlagVramValid) {
        rnSetStatU64(dict, "vramUsedBytes", snap.vramUsedBytes);
        rnSetStatU64(dict, "vramFreeBytes", snap.vramFreeBytes);
    }
    if (snap.flags & rn_accel_stats::kFlagClocksValid) {
        rnSetStatU32(dict, "Core Clock(MHz)", snap.coreClockMhz);
        rnSetStatU32(dict, "Memory Clock(MHz)", snap.memClockMhz);
    }
    if (snap.flags & rn_accel_stats::kFlagThermalValid) {
        const uint32_t tempC = snap.tempEdgeC ? snap.tempEdgeC : snap.tempHotspotC;
        rnSetStatU32(dict, "Temperature(C)", tempC);
    }
    if (snap.flags & rn_accel_stats::kFlagPowerValid) {
        rnSetStatU32(dict, "Total Power(W)", snap.totalPowerW);
    }
    if (snap.flags & rn_accel_stats::kFlagFanValid) {
        rnSetStatU32(dict, "Fan Speed(RPM)", snap.fanRpm);
        rnSetStatU32(dict, "Fan Speed(%)", snap.fanPct);
    }
    if (snap.flags & rn_accel_stats::kFlagVcnValid) {
        rnSetStatU32(dict, "VCN Activity(%)", snap.vcnUtilPct);
        rnSetStatU64(dict, "VCN Submits", snap.vcnSubmitCount);
    }
    if (snap.flags & rn_accel_stats::kFlagSdmaValid) {
        rnSetStatU32(dict, "SDMA Activity(%)", snap.sdmaUtilPct);
        rnSetStatU64(dict, "SDMA Submits", snap.sdmaSubmitCount);
    }
    rnKickUsageSync();
}

// The framebuffer of the card when the family did not give us one. The family makes the display pipe when the
// framebuffer is opened; the framebuffer of the system is a child of the PCI device and ours is a child of the
// probe, so the search goes two levels down. The first IOFramebuffer below the PCI device is the display.
static IOFramebuffer *rnFindFramebufferBelow(IOService *parent, unsigned depth) {
    if (!parent || depth > 3) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IOFramebuffer *found = nullptr;
    while (OSObject *entry = it->getNextObject()) {
        IOService *s = OSDynamicCast(IOService, entry);
        if (!s) continue;
        if (s->metaCast("IOFramebuffer")) { found = OSDynamicCast(IOFramebuffer, s); break; }
        if (!found) found = rnFindFramebufferBelow(s, depth + 1);
        if (found) break;
    }
    it->release();
    return found;
}

static void rnDiscoverFramebuffersBelow(IOService *parent, unsigned depth) {
    if (!parent || depth > 4) return;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return;
    while (OSObject *entry = it->getNextObject()) {
        IOService *s = OSDynamicCast(IOService, entry);
        if (!s) continue;
        if (s->metaCast("IOFramebuffer")) {
            if (IOFramebuffer *fb = OSDynamicCast(IOFramebuffer, s)) {
                uint32_t headIdx = 0;
                if (OSNumber *dn = OSDynamicCast(OSNumber, fb->getProperty("IOFBDependentIndex"))) {
                    headIdx = static_cast<uint32_t>(dn->unsigned32BitValue());
                }
                if (headIdx >= rn_navi33::multipipe::kMaxPipes) headIdx = 0;
                rnRegisterFramebuffer(fb, headIdx);
            }
        } else {
            rnDiscoverFramebuffersBelow(s, depth + 1);
        }
    }
    it->release();
}

static IOFramebuffer *rnFindFramebuffer() {
    rnDiscoverFramebuffersBelow(gProv, 0);
    IOFramebuffer *fb = gFbs[0] ? gFbs[0] : rnFindFramebufferBelow(gProv, 0);
    rnNote("the framebuffer of the card: %p (class %s, total heads=%u)",
           (void *)fb, fb ? fb->getMetaClass()->getClassName() : "-", gFbCount);
    return fb;
}

// The property of the geometry: the provider of the framebuffer first, the probe of the card after it. The two are the same on the 7800 XT and different on this machine.
static bool geometryProperty(const char *key, OSObject **out) {
    IOService *where[2];
    unsigned n = 0;
    if (gFb) where[n++] = gFb->getProvider();
    IOService *probe = rnProbeService();
    if (probe) where[n++] = probe;
    for (unsigned i = 0; i < n; i++) {
        if (!where[i]) continue;
        OSObject *value = where[i]->getProperty(key);
        if (value) { if (out) *out = value; return true; }
    }
    return false;
}

static bool geometryNumber(const char *key, uint64_t *out) {
    OSObject *value = nullptr;
    if (!geometryProperty(key, &value)) return false;
    OSNumber *n = OSDynamicCast(OSNumber, value);
    if (!n) return false;
    *out = n->unsigned64BitValue();
    return true;
}

static OSData *geometryData(const char *key) {
    OSObject *value = nullptr;
    if (!geometryProperty(key, &value)) return nullptr;
    return OSDynamicCast(OSData, value);
}

#pragma pack(push, 1)
struct RNVendorInfo {                    // command 1, 0x2c bytes
    uint32_t version; char name[0x20]; uint32_t vendorID; uint32_t vendorClass;
};
struct RNGpuCaps {                       // command 0x980, 0xdc bytes
    uint64_t portMask; uint64_t portFeature[3]; uint32_t count[4]; uint32_t maxFramebuffers; uint64_t pci; uint64_t framebuffer[20];
};
#pragma pack(pop)
static_assert(sizeof(RNVendorInfo) == 0x2c && sizeof(RNGpuCaps) == 0xdc, "the packed answer sizes the window server checks");
IOReturn RedNaviGraphicsControl::vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize, unsigned long *out, unsigned long *outSize, IOExternalMethodArguments *) {
    unsigned n = ++gControlCalls;
    if (n <= 60) rnNote("graphics control: command 0x%x, in %lu bytes, out %p, outSize %lu", cmd, inSize, (void *)out, outSize ? *outSize : 0);
    if (cmd == 1) {
        if (!out || !outSize || *outSize != sizeof(RNVendorInfo)) return kIOReturnBadArgument;
        RNVendorInfo *v = reinterpret_cast<RNVendorInfo *>(out);
        memset(v, 0, sizeof(*v));
        v->version = 0x30000;
        strlcpy(v->name, "AMD", sizeof(v->name));
        v->vendorID = 0x1002;
        v->vendorClass = 2;
        return kIOReturnSuccess;
    }
    // Command 3: asked right after command 1 when the object starts (the log shows out 4 bytes). The shipped AMD GPU wrangler (AMDRadeonX6000_AmdGpuWrangler, which answers only 1 and
    // 3) writes the 32-bit value 3 there and returns success; what the 3 means is not known (read from the class's code on this Mac, unverified here).
    if (cmd == 3) {
        if (!out || !outSize || *outSize < sizeof(uint32_t)) return kIOReturnBadArgument;
        *reinterpret_cast<uint32_t *>(out) = 3;
        return kIOReturnSuccess;
    }
    if (cmd == 0x980) {
        if (!out || !outSize || *outSize != sizeof(RNGpuCaps)) return kIOReturnBadArgument;
        RNGpuCaps *c = reinterpret_cast<RNGpuCaps *>(out);
        memset(c, 0, sizeof(*c));
        uint64_t fbPtrs[rn_navi33::multipipe::kMaxPipes] {};
        uint32_t nFbs = 0;
        for (uint32_t i = 0; i < rn_navi33::multipipe::kMaxPipes; i++) {
            if (gFbs[i]) fbPtrs[nFbs++] = reinterpret_cast<uint64_t>(gFbs[i]);
        }
        if (nFbs == 0 && gFb) fbPtrs[nFbs++] = reinterpret_cast<uint64_t>(gFb);
        const auto agdc = rn_navi33::multipipe::buildAgdcCaps(fbPtrs, nFbs);
        c->portMask = agdc.portMask ? agdc.portMask : (1ULL << 1);
        for (uint32_t i = 0; i < 4; i++) c->count[i] = agdc.count[i] ? agdc.count[i] : 1u;
        c->maxFramebuffers = agdc.maxFramebuffers ? agdc.maxFramebuffers : 1u;
        c->pci = reinterpret_cast<uint64_t>(gControlPCI);
        for (uint32_t i = 0; i < agdc.maxFramebuffers; i++) c->framebuffer[i] = agdc.framebuffers[i];
        if (agdc.maxFramebuffers == 0) c->framebuffer[0] = reinterpret_cast<uint64_t>(gFb);
        return kIOReturnSuccess;
    }
    // Command 0x921 (link configuration of one head) and 0x711 (extended capability, type 0x10 = plane scaler): both are what CoreDisplay's display-pipe set-up reads before it builds the
    // IOPresentment map. The layouts are those the reference driver answers, passed on as facts: 0x921 is 0xb0 bytes in and out (framebuffer index at +0, group at +4, flags at +8, a
    // timing record from +0x10, port at +0xa4, stream +0xa8, state +0xac); 0x711 is 0x196c bytes (index +0, type +4, count +8, entries of 0x32c bytes from +0xc). Timings come from the probe.
    if (cmd == 0x921 || cmd == 0x711) {
        uint32_t want = cmd == 0x921 ? 0xb0 : 0x196c;
        if (!in || !out || !outSize || inSize != want || *outSize != want) return kIOReturnBadArgument;
        if (out != in) memcpy(out, in, want);
        uint8_t *o = reinterpret_cast<uint8_t *>(out);
        uint32_t idx = *reinterpret_cast<uint32_t *>(o);
        const uint32_t maxHeads = gFbCount ? gFbCount : 1u;
        if (idx >= maxHeads) return kIOReturnBadArgument;
        OSData *td = geometryData("fb-timing");
        if (!td || td->getLength() != sizeof(RNModeTiming)) return kIOReturnNotFound;
        const RNModeTiming *m = reinterpret_cast<const RNModeTiming *>(td->getBytesNoCopy());
        if (cmd == 0x921) {
            memset(o + 4, 0, want - 4);
            *reinterpret_cast<int32_t *>(o + 4) = -1;
            *reinterpret_cast<uint64_t *>(o + 8) = 0x1 | 0x2 | 0x8;
            IODetailedTimingInformationV2 tv;
            memset(&tv, 0, sizeof(tv));
            uint64_t hz = static_cast<uint64_t>(m->pclk_khz) * 1000;
            tv.pixelClock = tv.minPixelClock = tv.maxPixelClock = hz;
            tv.horizontalActive = m->hactive; tv.horizontalBlanking = m->htotal - m->hactive;
            tv.horizontalSyncOffset = m->hfp; tv.horizontalSyncPulseWidth = m->hsync;
            tv.verticalActive = m->vactive; tv.verticalBlanking = m->vtotal - m->vactive;
            tv.verticalSyncOffset = m->vfp; tv.verticalSyncPulseWidth = m->vsync;
            tv.horizontalSyncConfig = m->hsync_pos ? 1 : 0; tv.verticalSyncConfig = m->vsync_pos ? 1 : 0;
            tv.numLinks = 1; tv.pixelEncoding = 1; tv.bitsPerColorComponent = 2; tv.colorimetry = 1; tv.dynamicRange = 1;
            static_assert(sizeof(IODetailedTimingInformationV2) == 160, "the record the answer holds is the V2 timing without its first 12 bytes (0x94)");
            memcpy(o + 0x10, reinterpret_cast<uint8_t *>(&tv) + 12, 0x94);
            *reinterpret_cast<uint32_t *>(o + 0xa4) = 1 + idx;
            *reinterpret_cast<uint32_t *>(o + 0xa8) = 0;
            *reinterpret_cast<uint32_t *>(o + 0xac) = 1;
            if (n <= 60) rnNote("0x921 answered: %ux%u, %llu Hz pixel clock, htotal %u vtotal %u", m->hactive, m->vactive, hz, m->htotal, m->vtotal);
            return kIOReturnSuccess;
        }
        uint32_t type = *reinterpret_cast<uint32_t *>(o + 4);
        if (type != 0x10) return kIOReturnUnsupported;
        memset(o + 8, 0, want - 8);
        *reinterpret_cast<uint32_t *>(o + 8) = 1;
        uint8_t *e = o + 0xc;
        uint32_t h = m->vactive, w = m->hactive;
        *reinterpret_cast<uint32_t *>(e + 0x000) = 0x80004; *reinterpret_cast<uint32_t *>(e + 0x01c) = 1;
        *reinterpret_cast<uint32_t *>(e + 0x024) = h; *reinterpret_cast<uint32_t *>(e + 0x028) = w;
        *reinterpret_cast<uint32_t *>(e + 0x02c) = h; *reinterpret_cast<uint32_t *>(e + 0x030) = w;
        *reinterpret_cast<uint32_t *>(e + 0x034) = 0x70007;
        *reinterpret_cast<uint32_t *>(e + 0x1a4) = 1;
        *reinterpret_cast<uint32_t *>(e + 0x1ac) = h; *reinterpret_cast<uint32_t *>(e + 0x1b0) = w;
        *reinterpret_cast<uint32_t *>(e + 0x1b4) = h; *reinterpret_cast<uint32_t *>(e + 0x1b8) = w;
        *reinterpret_cast<uint32_t *>(e + 0x1bc) = 0x70007;
        if (n <= 60) rnNote("0x711 type 0x10 answered: %ux%u", w, h);
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}
// Attach the control object to the PCI device now that the framebuffer exists (the answer to command 0x980 lists it). Thread context.
static void attachGraphicsControl() {
    if (!gFb || !gProv) { rnNote("graphics control: no framebuffer yet (%p) or no PCI device (%p): not attached", (void *)gFb, (void *)gProv); return; }
    RedNaviGraphicsControl *g = OSTypeAlloc(RedNaviGraphicsControl);
    if (!g) { rnNote("graphics control: no memory"); return; }
    gControlPCI = gProv;
    bool ok = g->init(nullptr) && g->attach(gProv) && g->start(gProv);
    rnNote("graphics control %p: init/attach/start -> %d", (void *)g, ok);
    if (!ok) { g->detach(gProv); g->release(); }
}

// The display pipe of this driver, as the real AMD pipe is built (AMDRadeonX5000_AMDAccelDisplayPipe derives from IOAccelDisplayPipe and redefines init, the framebuffer resource,
// the transaction interrupts and validate/perform/isTransactionComplete/submitTransaction, per tools/accel_vtable.py). First step: init and initFramebufferResource, logged; the rest is the
// family's. Boot-arg rednavi_accel2_pipe_class=1 makes newDisplayPipe hand this class to the family; rednavi_accel2_pipe_nores=1 makes initFramebufferResource not register a resource
// (what the family gets today is a stub IOAccelResource2, 384 bytes, which is not a scanout buffer).
class RedNaviDisplayPipe : public IOAccelDisplayPipe {
    OSDeclareDefaultStructors(RedNaviDisplayPipe)
public:
    bool init(IOGraphicsAccelerator2 *accel, IOAccelDisplayMachine *machine, IOFramebuffer *fb, unsigned int index) override;
    long initFramebufferResource(unsigned int index, IOAccelResource2 *res) override;
    long destroyFramebufferResource(unsigned int index, IOAccelResource2 *res) override;
    long validateTransaction(IOAccelDisplayPipeTransaction2 *tx) override;
    long performTransaction(IOAccelDisplayPipeTransaction2 *tx) override;
    bool isTransactionComplete(IOAccelDisplayPipeTransaction2 *tx) override;
    long submitTransaction(IOAccelDisplayPipeTransaction2 *tx) override;
    virtual void rnPadP0(); virtual void rnPadP1(); virtual void rnPadP2(); virtual void rnPadP3();
};
static_assert(sizeof(RedNaviDisplayPipe) == 792, "IOAccelDisplayPipe is 792 bytes in the registry");
OSDefineMetaClassAndStructors(RedNaviDisplayPipe, IOAccelDisplayPipe)
void RedNaviDisplayPipe::rnPadP0() {} void RedNaviDisplayPipe::rnPadP1() {} void RedNaviDisplayPipe::rnPadP2() {} void RedNaviDisplayPipe::rnPadP3() {}
bool RedNaviDisplayPipe::init(IOGraphicsAccelerator2 *accel, IOAccelDisplayMachine *machine, IOFramebuffer *fb, unsigned int index) {
    bool ok = IOAccelDisplayPipe::init(accel, machine, fb, index);
    rnNote("RedNaviDisplayPipe::init(%p, %p, %p, %u) -> %d", (void *)accel, (void *)machine, (void *)fb, index, ok);
    return ok;
}
long RedNaviDisplayPipe::initFramebufferResource(unsigned int index, IOAccelResource2 *res) {
    uint32_t nores = 0;
    PE_parse_boot_argn("rednavi_accel2_pipe_nores", &nores, sizeof(nores));
    rnNote("RedNaviDisplayPipe::initFramebufferResource(%u, %p), %s", index, (void *)res, nores ? "no resource registered" : "scanout memory");
    if (nores) return 0;
    // The scanout the probe published (physical address, pitch and height of the live mode) is read from the framebuffer's provider, or from the probe of the card.
    uint64_t phys = 0, pitch = 0, height = 0;
    if (!geometryNumber("fb-scanout-phys", &phys) || !geometryNumber("fb-pitch", &pitch) || !geometryNumber("fb-height", &height) || !phys || !pitch || !height) {
        rnNote("initFramebufferResource: no usable scanout (phys %llx, pitch %llu, height %llu): NULL", phys, pitch, height);
        return 0;
    }
    uint64_t bytes = pitch * height;
    RedNaviScanoutMemory *m = OSTypeAlloc(RedNaviScanoutMemory);
    if (!m) return 0;
    m->init(static_cast<IOGraphicsAccelerator2 *>(gSelf), nullptr, res, bytes, nullptr);
    uint8_t *b = reinterpret_cast<uint8_t *>(m);
    rnNote("scanout memory %p after init: +0x40 %llx, +0xc0 %llx, +0xc8 %llx", (void *)m, *reinterpret_cast<uint64_t *>(b + 0x40), *reinterpret_cast<uint64_t *>(b + 0xc0), *reinterpret_cast<uint64_t *>(b + 0xc8));
    *reinterpret_cast<uint64_t *>(b + 0x40) = bytes;
    *reinterpret_cast<uint64_t *>(b + 0xc8) = phys;
    rnNote("scanout memory: physical %llx, %llu bytes (pitch %llu x height %llu)", phys, bytes, pitch, height);
    gScanout[gScanoutNext] = m; gScanoutNext = (gScanoutNext + 1) % kScanoutRing; if (gScanoutCount < kScanoutRing) gScanoutCount++;
    return reinterpret_cast<long>(m);
}
long RedNaviDisplayPipe::destroyFramebufferResource(unsigned int index, IOAccelResource2 *res) {
    rnNote("RedNaviDisplayPipe::destroyFramebufferResource(%u, %p)", index, (void *)res);
    return IOAccelDisplayPipe::destroyFramebufferResource(index, res);
}

// A display transaction copies plane 0, layer 0 to the live scanout. The
// write-combined BAR stores must drain before the family retires it.
static IOLock *gXferLock;
struct ScanMapEntry {
    IOMemoryMap *map;
    uint64_t phys;
    uint64_t bytes;
    uint64_t lastUse;
};
static constexpr unsigned kScanMapSlots = 4;
static ScanMapEntry gScanMaps[kScanMapSlots];
static uint64_t gScanMapTick;
static uint32_t gXferCount, gPresentedCount, gDirectCount, gCpuFlipCount;
static rn_dcn_scanout::ExtraCpuStores gExtraStores;
static bool gStreamScanout;
static bool gPextPacking;
static bool gDeltaScanout;
static rn_scanout::ScanoutDelta gDelta;
static uint64_t gDeltaReceipt;
static uint8_t *gDeltaStorage;
static size_t gDeltaCapacity;
static uint32_t gSubmitMode = 1;
static void rnPublishCount(const char *name, uint32_t count) {
    if (gSelf) gSelf->setProperty(name, count, 32);
}
static void rnPublishFrameCount(const char *name, uint32_t count) {
    // Bound registry writes while retaining sub-second resolution at desktop rates.
    if (count == 1 || count % 8 == 0) rnPublishCount(name, count);
}
static uint8_t *scanoutCPU(uint64_t phys, uint64_t bytes) {    // caller holds gXferLock
    if (!phys || !bytes) return nullptr;
    unsigned victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (unsigned i = 0; i < kScanMapSlots; i++) {
        ScanMapEntry &e = gScanMaps[i];
        if (e.map && e.phys == phys && e.bytes == bytes) {
            e.lastUse = ++gScanMapTick;
            return reinterpret_cast<uint8_t *>(e.map->getVirtualAddress());
        }
        if (!e.map) {
            victim = i;
            oldest = 0;
        } else if (e.lastUse < oldest) {
            oldest = e.lastUse;
            victim = i;
        }
    }
    ScanMapEntry &slot = gScanMaps[victim];
    if (slot.map) {
        slot.map->release();
        slot = {};
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, bytes, kIODirectionInOut);
    if (!md) return nullptr;
    IOMemoryMap *map = md->map(kIOMapWriteCombineCache);
    md->release();
    if (!map) return nullptr;
    slot = {map, phys, bytes, ++gScanMapTick};
    return reinterpret_cast<uint8_t *>(map->getVirtualAddress());
}
// All shadow access is serialized with the WC mappings by gXferLock.
static void releaseScanoutDelta() {
    gDelta = {};
    gDeltaReceipt = 0;
    if (gDeltaStorage) IOFree(gDeltaStorage, gDeltaCapacity);
    gDeltaStorage = nullptr;
    gDeltaCapacity = 0;
}
static bool copyScanoutDelta(uint8_t *dst, const uint8_t *src, size_t bytes,
                             const rn_dcn_scanout::CpuScanoutSlot &slot, size_t &skipped) {
    const size_t need = rn_scanout::ScanoutDelta::preferredStorage(bytes);
    if (!need) {
        releaseScanoutDelta();
        return false;
    }
    if (need > gDeltaCapacity) {
        releaseScanoutDelta();
        gDeltaStorage = static_cast<uint8_t *>(IOMalloc(need));
        if (!gDeltaStorage) {
            // Do not retry a large allocation on every display transaction.
            gDeltaScanout = false;
            rnNote("scanout shadow allocation failed, resuming full copies");
            return false;
        }
        gDeltaCapacity = need;
    }
    return gDelta.copy(dst, src, bytes, slot, gDeltaStorage, gDeltaCapacity, skipped);
}
static void releaseScanoutMaps() {
    auto clear = []() {
        releaseScanoutDelta();
        for (unsigned i = 0; i < kScanMapSlots; i++) {
            if (gScanMaps[i].map) gScanMaps[i].map->release();
            gScanMaps[i] = {};
        }
        gScanMapTick = 0;
    };
    if (gXferLock) {
        IOLockLock(gXferLock);
        clear();
        IOLockUnlock(gXferLock);
    } else {
        clear();
    }
}
// The family calls these around the transaction. Their being called at all says that the family reached this pipe; the
// log says the transaction never got this far (2026-11-17).
long RedNaviDisplayPipe::validateTransaction(IOAccelDisplayPipeTransaction2 *tx) {
    static uint32_t seen;
    const uint32_t count = __atomic_add_fetch(&seen, 1, __ATOMIC_RELAXED);
    rnPublishFrameCount("rednavi-accel2-validated", count);
    if (count <= 5) rnNote("RedNaviDisplayPipe::validateTransaction(%p)", (void *)tx);
    return 0;
}
bool RedNaviDisplayPipe::isTransactionComplete(IOAccelDisplayPipeTransaction2 *tx) { static unsigned seen; if (seen++ < 5) rnNote("RedNaviDisplayPipe::isTransactionComplete(%p)", (void *)tx); return true; }
// The family asks the driver to submit the transaction (the slot 279) and keeps the answer in the transaction (tx+0x58). The answer says who
// does the work: 0 means "the driver has done it already" and the family only retires the transaction, 0xe00002d8 means "the driver is working
// on it" and the family then calls our performTransaction and completes the transaction itself, and 0xe0014042 (the value of the family's own
// stub) means "the driver does not submit it" and the family asks the display machine, whose answer decides. The reference driver of this Mac
// overrides this slot (AMDRadeonX5000_AMDAccelDisplayPipe::submitTransaction, 0x4367b72) and does the work itself. Boot-arg
// rednavi_accel2_submit chooses the answer: 0 the driver does the work itself, 1 the family drives the transaction (the default), 2 the value of
// the family's own stub.
long RedNaviDisplayPipe::submitTransaction(IOAccelDisplayPipeTransaction2 *tx) {
    static uint32_t seen;
    const uint32_t count = __atomic_add_fetch(&seen, 1, __ATOMIC_RELAXED);
    rnPublishFrameCount("rednavi-accel2-submitted", count);
    if (count <= 5) rnNote("RedNaviDisplayPipe::submitTransaction(%p)", (void *)tx);
    if (gSubmitMode == 0) return 0;
    if (gSubmitMode == 2) return static_cast<long>(0xe0014042u);
    return static_cast<long>(0xe00002d8u);
}
// CPU copies accepted for scanout. Only DCN's latched counter confirms a flip.
static void rnPublishFrames(uint32_t n) {
    rnPublishFrameCount("rednavi-accel2-frames", n);
}

// The property the daemon that restarts the window server waits for: the display update has to be served before the window server is put on
// the accelerated path (on the accelerated path without a display update that works, every frame is built and thrown away).
static void rnPublishDisplayReady() {
    static bool done;
    if (done || !gSelf) return;
    done = true;
    gSelf->setProperty("rednavi-accel2-display-ready", kOSBooleanTrue);
    rnNote("rednavi-accel2-display-ready published: a frame reached scanout");
}

static_assert(rn_scanout::packArgb2101010ToBgra8((2u << 30) | (1023u << 20) | (512u << 10) | 3u) == 0xaaff8000u,
              "l10r to BGRA channel layout");

long RedNaviDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *tx) {
    const uint32_t n = __atomic_add_fetch(&gXferCount, 1, __ATOMIC_RELAXED);
    rnPublishFrameCount("rednavi-accel2-performed", n);
    bool say = n <= 6 || n % 600 == 0;
    void *surfP = tx->getPlaneIOSurface(0, 0), *resP = tx->getPlaneResource(0, 0);
    if (say) rnNote("performTransaction #%u: tx %p, plane(0,0) surface %p, resource %p", n, (void *)tx, surfP, resP);
    if (n <= 3) {   // measurement: where WindowServer puts the planes (the transaction keeps a table of 112-byte plane records at +56)
        rnNote("  tx id %u, dirty bits %x, options %x", tx->getTransactionID(), tx->getTransactionDirtyBits(), tx->getTransactionOptions());
        rnDumpWords("  tx", tx, 0x60);
        const uint8_t *planes = *reinterpret_cast<uint8_t *const *>(reinterpret_cast<const uint8_t *>(tx) + 56);
        if (planes) for (unsigned pl = 0; pl < 3; pl++) for (unsigned l = 0; l < 2; l++)
            rnNote("  plane %u layer %u: surface %p resource %p", pl, l, tx->getPlaneIOSurface(pl, l), tx->getPlaneResource(pl, l));
        if (planes) rnDumpWords("  plane0 record", planes, 112);
    }
    if (!surfP) return 0;                                   // nothing to show on plane 0 (or a resource source, not handled yet)
    IOSurface *surf = static_cast<IOSurface *>(surfP);
    IOService *prov = gFb ? gFb->getProvider() : nullptr;
    {   // The Metal plug-in renders CoreDisplay's passes on the card and copies each finished frame into the scanout itself (RN_PRESENT_FRAME_DONE): then the surface is not read here.
        static const OSSymbol *framesSym;
        if (!framesSym) framesSym = OSSymbol::withCString("rednavi-gpu-frames");
        uint32_t direct = 0;
        if (prov && framesSym && prov->callPlatformFunction(framesSym, true, &direct, nullptr, nullptr, nullptr) == kIOReturnSuccess && direct) {
            if (say) rnNote("  the plug-in puts the frames into the scanout itself: not copied");
            rnPublishDisplayReady();
            return 0;
        }
    }
    uint64_t phys = 0, pitch = 0, height = 0, width = 0;
    if (!geometryNumber("fb-scanout-phys", &phys) || !geometryNumber("fb-pitch", &pitch) || !geometryNumber("fb-height", &height) || !geometryNumber("fb-width", &width)) return 0;
    uint32_t sw = surf->getWidth(), sh = surf->getHeight(), sp = surf->getBytesPerRow(), fmt = surf->getPixelFormat();
    if (say) rnNote("  surface %ux%u pitch %u format %08x; scanout %llux%llu pitch %llu", sw, sh, sp, fmt, width, height, pitch);
    uint64_t depthIdx = 0;
    const bool depthKnown = geometryNumber("fb-depth-index", &depthIdx);
    // The display update may be a 1920x1080 window of an 8192x4320
    // surface. CoreDisplay can also submit l10r at scanout depth zero.
    const auto source = gRegion.source(sw, sh, sp, fmt, width, height, depthIdx);
    const uint64_t sx = source.x, sy = source.y, rw = source.w, rh = source.h;
    const bool convert10To8 = source.converted;
    if (say && (sw != width || sh != height))
        rnNote("  the visible rectangle of the shape: %llu by %llu at %llu %llu of the surface %ux%u", rw, rh, sx, sy, sw, sh);
    const auto plane = rn_dcn_scanout::transactionPlane(source, width, height, pitch, depthIdx, depthKnown);
    if (!plane.supported) {
        if (say) rnNote("  unsupported surface format, pitch or source window: not copied");
        return 0;
    }
    if (!gXferLock) return 0;
    IOLockLock(gXferLock);
    IOService *probe = rnProbeService();
    const bool direct = probe && probe->getProperty("rednavi-dcn-direct-capable");
    bool reused = false;
    if (direct && plane.fullSurfaceDirect) {
        const IOReturn present = probe->callPlatformFunction("rednavi-dcn-present-surface", false,
            reinterpret_cast<void *>(static_cast<uintptr_t>(surf->getSurfaceID())),
            reinterpret_cast<void *>(static_cast<uintptr_t>(surf->getUnlockSeed())), &reused,
            plane.native ? reinterpret_cast<void *>(rn_dcn_scanout::kPackedBgraPlane) : nullptr);
        // Busy means the probe retained a valid GPU frame because this
        // destination's host copy may be stale. Do not copy or restore it.
        if (present == kIOReturnSuccess || present == kIOReturnBusy) {
            if (gDeltaStorage) releaseScanoutDelta();
            if (present == kIOReturnSuccess) {
                if (!reused) rnPublishFrameCount("rednavi-accel2-dcn-flips", ++gDirectCount);
                rnPublishDisplayReady();
            }
            IOLockUnlock(gXferLock);
            return 0;
        }
    }
    IOMemoryDescriptor *md = surf->getMemoryDescriptor();
    if (!md) {
        if (say) rnNote("  surface has no memory descriptor");
        IOLockUnlock(gXferLock);
        return 0;
    }
    uint64_t mapStart = 0;
    if (say) clock_get_uptime(&mapStart);
    const uint64_t frameBytes = pitch * height;
    IOReturn pr = kIOReturnNotReady;
    IOMemoryMap *src = nullptr;
    auto mapSource = [&]() -> const uint8_t * {
        pr = md->prepare();
        if (pr == kIOReturnSuccess) src = md->map(kIOMapReadOnly);
        if (!src || src->getLength() < static_cast<uint64_t>(sp) * sh) return nullptr;
        return reinterpret_cast<const uint8_t *>(src->getVirtualAddress());
    };
    auto finishTransaction = [&]() -> long {
        if (src) src->release();
        if (pr == kIOReturnSuccess) md->complete();
        IOLockUnlock(gXferLock);
        return 0;
    };
    const uint8_t *sb = nullptr;
    const uint64_t previous = gDeltaReceipt;
    gDeltaReceipt = 0;
    rn_dcn_scanout::CpuScanoutSlot cpuSlot {};
    rn_dcn_scanout::CpuScanoutLayout layout {
        static_cast<uint32_t>(width), static_cast<uint32_t>(height), pitch, depthIdx, false
    };
    static const OSSymbol *cpuAcqSym, *cpuFlipSym, *cpuCancelSym;
    bool useCpuFlip = false;
    if (direct && probe) {
        if (!cpuAcqSym) cpuAcqSym = OSSymbol::withCString("rednavi-dcn-cpu-acquire");
        if (!cpuFlipSym) cpuFlipSym = OSSymbol::withCString("rednavi-dcn-cpu-flip");
        if (!cpuCancelSym) cpuCancelSym = OSSymbol::withCString("rednavi-dcn-cpu-cancel");
        rn_dcn_scanout::CpuAcquireOptions options {};
        if (!plane.fullSurfaceDirect) {
            options.croppedId = surf->getSurfaceID();
            options.croppedSeed = surf->getUnlockSeed();
        }
        if (gDeltaScanout && previous && plane.native && gDelta.mayRepeat()) {
            // An exact host comparison is safe even when all three WC
            // slots are busy. P4 still has to confirm the resident output.
            sb = mapSource();
            if (!sb) return finishTransaction();
            if (gDelta.identical(sb, frameBytes)) {
                asm volatile("sfence" ::: "memory");
                options.publication = previous;
            }
        }
        const IOReturn acquired = cpuAcqSym && cpuFlipSym && cpuCancelSym ? probe->callPlatformFunction(
                cpuAcqSym, false, &cpuSlot,
                reinterpret_cast<void *>(static_cast<uintptr_t>(frameBytes)),
                &layout, (options.publication || options.croppedId) ? &options : nullptr) : kIOReturnNoMemory;
        if (acquired == kIOReturnAborted) {
            // Unknown pending flip or a stale snapshot. The framebuffer
            // fallback would use the same unverified geometry and ownership.
            gDelta.invalidate();
            return finishTransaction();
        }
        if (acquired == kIOReturnSuccess) {
            if (options.confirmed && options.publication == previous && previous && !cpuSlot.slot) {
                gDeltaReceipt = previous;
                rnPublishDisplayReady();
                return finishTransaction();
            }
            if (!cpuSlot.slot || cpuSlot.slot > rn_dcn_scanout::Queue::kMaxSlots ||
                !cpuSlot.phys || cpuSlot.bytes < frameBytes) {
                probe->callPlatformFunction(cpuCancelSym, false, &cpuSlot, nullptr, nullptr, nullptr);
                return finishTransaction();
            }
            useCpuFlip = true;
        }
    }
    uint8_t *dst = useCpuFlip ? scanoutCPU(cpuSlot.phys, frameBytes) : nullptr;
    if (useCpuFlip && !dst) {
        probe->callPlatformFunction(cpuCancelSym, false, &cpuSlot, nullptr, nullptr, nullptr);
        useCpuFlip = false;
    }
    if (!dst && phys) dst = scanoutCPU(phys, frameBytes);
    if (dst && !sb) sb = mapSource();
    if (dst && sb) {
        uint64_t copyStart = 0;
        if (say) clock_get_uptime(&copyStart);
        const size_t rowBytes = width * 4;
        const uint8_t *visible = sb + sy * sp + sx * 4;
        const bool scaled = rw != width || rh != height;
        bool streamed = false;
        size_t skipped = 0;
        if (gDeltaScanout && useCpuFlip && layout.exclusive && !convert10To8 &&
            !scaled && sp == rowBytes && pitch == rowBytes) {
            streamed = copyScanoutDelta(dst, visible, frameBytes, cpuSlot, skipped);
        } else if (gDeltaStorage) {
            // Any other writer, format conversion, padding or scaling breaks
            // the relationship between the shadow and the reserved slots.
            if (!layout.exclusive) releaseScanoutDelta();
            else gDelta.invalidate();
        }
        if (!streamed && !scaled) {
            if (convert10To8) {
                streamed = gStreamScanout && rn_scanout::copyL10rToBgraRows(dst, pitch, visible, sp, width, height, gPextPacking);
                if (!streamed) {
                    for (uint64_t y = 0; y < height; y++) {
                        const uint32_t *s = reinterpret_cast<const uint32_t *>(visible + y * sp);
                        uint32_t *d = reinterpret_cast<uint32_t *>(dst + y * pitch);
                        for (uint64_t x = 0; x < width; x++) d[x] = rn_scanout::packArgb2101010ToBgra8(s[x]);
                    }
                }
            } else {
                streamed = gStreamScanout && rn_scanout::copyPackedRows(dst, pitch, visible, sp, rowBytes, height);
                if (!streamed) {
                    if (sp == rowBytes && pitch == rowBytes) memcpy(dst, visible, rowBytes * height);
                    else for (uint64_t y = 0; y < height; y++) memcpy(dst + y * pitch, visible + y * sp, rowBytes);
                }
            }
        } else if (!streamed) {
#if defined(__x86_64__)
            streamed = gStreamScanout && rn_scanout::copyScaledRows(
                dst, pitch, visible, sp, width, height, rw, rh, convert10To8, gPextPacking);
#endif
            if (!streamed)
                rn_scanout::scaleRowsFallback(dst, pitch, visible, sp, width, height, rw, rh, convert10To8);
        }
        asm volatile("sfence" ::: "memory");
        uint64_t copyEnd = 0;
        if (say) clock_get_uptime(&copyEnd);
        bool cpuFlipped = false;
        bool accepted = true;
        if (useCpuFlip) {
            uint64_t receipt = 0;
            const IOReturn flipRc = probe->callPlatformFunction(cpuFlipSym, false, &cpuSlot,
                reinterpret_cast<void *>(static_cast<uintptr_t>(skipped)),
                plane.native && layout.exclusive && gDelta.mayRepeat() ? &receipt : nullptr, nullptr);
            if (flipRc == kIOReturnSuccess) {
                cpuFlipped = true;
                gDeltaReceipt = receipt;
                rnPublishFrameCount("rednavi-accel2-cpu-flips", ++gCpuFlipCount);
            } else {
                accepted = false;
                gDelta.invalidate();
                // Busy/aborted may mean another owner has taken over mid-copy.
                if (flipRc == kIOReturnIOError &&
                    probe->callPlatformFunction("rednavi-dcn-restore-surface", false, nullptr, nullptr, nullptr, nullptr) == kIOReturnIOError)
                    rnPublishCount("rednavi-accel2-restore-failures", 1);
            }
        } else if (direct) {
            const IOReturn restored = probe->callPlatformFunction("rednavi-dcn-restore-surface", false, nullptr, nullptr, nullptr, nullptr);
            accepted = restored == kIOReturnSuccess;
            if (restored == kIOReturnIOError) rnPublishCount("rednavi-accel2-restore-failures", 1);
        }
        if (gExtraStores.record(rowBytes * height, skipped, useCpuFlip, accepted) && gSelf) {
            if (accepted) gSelf->setProperty("rednavi-accel2-framebuffer-bytes", gExtraStores.framebuffer.bytes, 64);
            else gSelf->setProperty("rednavi-accel2-rejected-bytes", gExtraStores.rejected.bytes, 64);
        }
        if (accepted) {
            rnPublishFrames(++gPresentedCount);
            rnPublishDisplayReady();
        }
        if (say) {   // a sample of the surface that was copied: how many of 4096 spread pixels are not black (alpha ignored), and a few values
            uint64_t mapNs, copyNs;
            absolutetime_to_nanoseconds(copyStart - mapStart, &mapNs);
            absolutetime_to_nanoseconds(copyEnd - copyStart, &copyNs);
            unsigned nz = 0; uint32_t v0 = 0, v1 = 0, v2 = 0;
            for (unsigned i = 0; i < 4096; i++) {
                uint64_t y = (static_cast<uint64_t>(i) * 2654435761u) % height, x = (static_cast<uint64_t>(i) * 40503u) % width;
                const uint64_t yy = sy + y * rh / height, xx = sx + x * rw / width;
                uint32_t px = *reinterpret_cast<const uint32_t *>(sb + yy * sp + xx * 4);
                if (convert10To8) px = rn_scanout::packArgb2101010ToBgra8(px);
                if (px & (depthIdx == 1u ? 0x3fffffffu : 0x00ffffffu)) nz++;
                if (i == 0) v0 = px; else if (i == 1) v1 = px; else if (i == 2) v2 = px;
            }
            rnNote("  copied%s; %u of 4096 sampled pixels are not black (first three: %08x %08x %08x)", convert10To8 ? " l10r -> BGRA" : "", nz, v0, v1, v2);
            rnNote("  scanout map %llu us, copy and drain %llu us (%s, cpu-slot %u), skipped %llu bytes, accepted %d, scaled %d, pext %d",
                   mapNs / 1000, copyNs / 1000, streamed ? "stream" : convert10To8 ? "l10r" : "legacy",
                   cpuFlipped ? cpuSlot.slot : 0u, static_cast<uint64_t>(skipped), accepted, scaled,
                   streamed && convert10To8 && gPextPacking);
        }
    } else {
        if (useCpuFlip) probe->callPlatformFunction(cpuCancelSym, false, &cpuSlot, nullptr, nullptr, nullptr);
        if (say) rnNote("  copy skipped: scanout map %p, surface prepare %x, map %p", (void *)dst, pr, (void *)src);
    }
    return finishTransaction();
}

// Client type that opens the probe's compute connection through this accelerator; the plug-in's bridge (mesa-bridge/src/ac_apple_iokit.c) uses the same number.
static const UInt32 kRNComputeClientType = 0x524e4301;

class RedNaviAccel2 : public IOGraphicsAccelerator2 {
    OSDeclareDefaultStructors(RedNaviAccel2)
    void *allocByName(const char *hook, const char *cls);
    void *makeTask(const char *hook, unsigned int n);
    template <class T> void *allocStub(const char *hook) {
        if (gStage < 2) { rnNote("%s called (stage %u: refused)", hook, gStage); return nullptr; }
        T *o = OSTypeAlloc(T);
        rnNote("%s: %u bytes -> %p", hook, (unsigned)sizeof(T), (void *)o);
        return o;
    }
public:
    void dumpWords(const char *what, const void *p, uint32_t bytes);
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    // The display pipe (docs/M6_ACCELERATOR_STUDY.md, section 3): WindowServer opens client type 4 of the accelerator and the family answers kIOReturnUnsupported when no pipe exists for the framebuffer.
    // Both hooks log and call the family; start() calls createDisplayPipe for the framebuffer when it appears.
    void *newDisplayPipe() override;
    // Logged: what the family answers; boot-arg rednavi_accel2_headless=1 keeps the family's answer, default is false (a head exists, the display is composed by this accelerator).
    bool configIsHeadless() override;
    void *createDisplayPipe(IOFramebuffer *fb, unsigned int index) override;
    // Logged only: which client types the clients ask for (the display pipe's among them) and what the family answers.
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
    // The 17 pure virtuals, written out because each one logs its own arguments.
    void *getStampMemory(unsigned int *size) override;
    void *newEventMachine() override;
    void *createUserGPUTask() override;
    void populateAccelConfig(IOAccelConfig *cfg) override;
    bool configureDevice(IOPCIDevice *pci) override;
    bool teardownDevice(IOPCIDevice *pci) override;
    void *createKernelGPUTask() override;
    void *newDisplayMachine() override;
    void *newGLContext() override;
    void *newCLContext() override;
    void *newSurface() override;
    void *new2DContext() override;
    void *newVideoContext() override;
    void *newSysMemory() override;
    void *newVidMemory() override;
    void *newResource() override;
    void *newStatistics() override;
    void *newMemoryMap() override;
    // kxld refuses a subclass whose vtable is shorter than the superclass's; same padding as RedNaviAccel.
    virtual void rnPad0(); virtual void rnPad1(); virtual void rnPad2(); virtual void rnPad3(); virtual void rnPad4(); virtual void rnPad5(); virtual void rnPad6(); virtual void rnPad7();
};

OSDefineMetaClassAndStructors(RedNaviAccel2, IOGraphicsAccelerator2)

void RedNaviAccel2::rnPad0() {} void RedNaviAccel2::rnPad1() {} void RedNaviAccel2::rnPad2() {} void RedNaviAccel2::rnPad3() {}
void RedNaviAccel2::rnPad4() {} void RedNaviAccel2::rnPad5() {} void RedNaviAccel2::rnPad6() {} void RedNaviAccel2::rnPad7() {}

void RedNaviAccel2::dumpWords(const char *what, const void *p, uint32_t bytes) {
    const uint32_t *w = static_cast<const uint32_t *>(p);
    for (uint32_t i = 0; i < bytes / 4; i += 8) {
        char s[96];
        int len = 0;
        for (uint32_t j = i; j < i + 8 && j < bytes / 4; j++) len += snprintf(s + len, sizeof(s) - (size_t)len, "%s%08x", j > i ? " " : "", w[j]);
        rnNote("%s +0x%x: %s", what, i * 4, s);
    }
}

// An instance of the family's concrete class by name, via its metaclass (no header needed). NULL if the class is not registered or is abstract (an abstract class's
// metaclass alloc() returns NULL). The object is not initialised: the family's caller is expected to do that, which is one of the things this stage finds out.
void *RedNaviAccel2::allocByName(const char *hook, const char *cls) {
    if (gStage < 2) { rnNote("%s called (stage %u: refused)", hook, gStage); return nullptr; }
    const OSSymbol *sym = OSSymbol::withCString(cls);
    const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    if (sym) sym->release();
    if (!mc) { rnNote("%s: class %s is not registered", hook, cls); return nullptr; }
    OSObject *o = mc->alloc();
    rnNote("%s: %s size %u -> %p%s", hook, cls, mc->getClassSize(), o, o ? "" : " (abstract)");
    return o;
}

IOService *RedNaviAccel2::probe(IOService *provider, SInt32 *score) {
    uint32_t arg = 0;
    if (!PE_parse_boot_argn("rednavi_accel2", &arg, sizeof(arg))) {
        uint32_t p4 = 0, n33fb = 0, fbOpt = 0;
        PE_parse_boot_argn("rednavi_navi33_unsafe_p4", &p4, sizeof(p4));
        PE_parse_boot_argn("rednavi_navi33_fb", &n33fb, sizeof(n33fb));
        PE_parse_boot_argn("rednavi_fb", &fbOpt, sizeof(fbOpt));
        if (p4 == 1 || n33fb == 1 || fbOpt == 1) arg = 3;
    }
    if (arg == 0) return nullptr;
    gStage = arg;
    // A card with no display here (no rednavi_fb=1) is attached only after the probe has brought it up and registered. On the RX 7600 (2026-11-22) this kext being attached
    // during the bring-up was enough to break the probe's graphics ring (gfx-test ok 0, MES graphics queue at step 4); the same boot with this kext loaded but its probe
    // refused gave ok 1 and step 7, and the wait in start() did not help. Until the probe is registered this refuses, and a thread call re-runs the matching of the PCI device
    // once it is. A card that drives the display keeps the early attach: WindowServer decides in its first seconds whether Metal can composite.
    uint32_t fb = 0;
    PE_parse_boot_argn("rednavi_fb", &fb, sizeof(fb));
    IOService *probeSvc = nullptr;
    if (provider) {
        OSDictionary *match = IOService::serviceMatching("RedNaviProbe");
        probeSvc = match ? IOService::copyMatchingService(match) : nullptr;
        if (match) match->release();
    }
    const rn_accel2::MetalGateDecision gateDecision = rnCheckNavi33MetalGate(provider, probeSvc, /*inProbe=*/true);
    if (rn_accel2::isMetalGateBlocked(gateDecision)) {
        if (probeSvc) probeSvc->release();
        rnRecordMetalGateBlocked(provider, nullptr, "probe()", gateDecision);
        return nullptr;
    }
    if (!fb && provider && !probeSvc) {
        static uint32_t rematchScheduled = 0;
        if (__atomic_exchange_n(&rematchScheduled, 1u, __ATOMIC_ACQ_REL) == 0u) {
            provider->retain();
            thread_call_t rematch = thread_call_allocate([](thread_call_param_t p, thread_call_param_t) {
                IOService *pci = static_cast<IOService *>(p);
                OSDictionary *m = IOService::serviceMatching("RedNaviProbe");
                IOService *svc = m ? IOService::waitForMatchingService(m, 900ULL * 1000000000ULL) : nullptr;
                if (m) m->release();
                if (svc) { svc->release(); pci->registerService(); }      // matching runs again on the PCI device, and this probe() now accepts
                pci->release();
            }, provider);
            if (rematch) {
                thread_call_enter(rematch);
            } else {
                __atomic_store_n(&rematchScheduled, 0u, __ATOMIC_RELEASE);
                provider->release();
            }
        }
        return nullptr;
    }
    if (probeSvc) probeSvc->release();
    if (provider) {
        if (gateDecision == rn_accel2::MetalGateDecision::AllowOverride) {
            IOLog("RedNaviAccel2: WARNING: proceeding on Navi 33 via %s\n", rn_accel2::metalGateReason(gateDecision));
        } else {
            provider->removeProperty("rednavi-accel2-gate-blocked");
        }
    }
    if (!gLogLock) gLogLock = IOLockAlloc();
    if (!gXferLock) gXferLock = IOLockAlloc();
    if (!gUpLock) gUpLock = IOLockAlloc();
    if (!gUsageLock) gUsageLock = IOLockAlloc();
    if (!gUsageSyncCall) gUsageSyncCall = thread_call_allocate(rnSyncUsageNodes, nullptr);
    if (!gLog) gLog = OSArray::withCapacity(256);
    gProv = provider;
    rnNote("probe on %s, stage %u", provider ? provider->getName() : "?", gStage);
    return IOService::probe(provider, score);
}

static uint32_t rnReadVramMB() {
    if (gProv) {
        static const char *const keys[] = {"rednavi-vram-mb", "VRAM,totalMB"};
        for (const char *key : keys) {
            OSObject *v = gProv->copyProperty(key);
            if (!v) continue;
            uint32_t mb = 0;
            if (OSNumber *n = OSDynamicCast(OSNumber, v)) {
                mb = n->unsigned32BitValue();
            } else if (OSData *d = OSDynamicCast(OSData, v)) {
                if (d->getLength() >= sizeof(uint32_t) && d->getBytesNoCopy())
                    memcpy(&mb, d->getBytesNoCopy(), sizeof(mb));
            }
            v->release();
            if (mb) return mb;
        }
    }
    if (IOService *probe = rnProbeService()) {
        OSObject *pf = probe->copyProperty("navi33-memory-preflight");
        if (pf) {
            uint32_t mb = 0;
            if (OSDictionary *dict = OSDynamicCast(OSDictionary, pf)) {
                if (OSNumber *n = OSDynamicCast(OSNumber, dict->getObject("vram_mib")))
                    mb = n->unsigned32BitValue();
            }
            pf->release();
            if (mb) return mb;
        }
    }
    return 0;
}

// True when a framebuffer kext is enabled for this card (Navi 32: rednavi_fb=1, Navi 33: rednavi_navi33_fb=1).
static bool rnHasDisplayFb() {
    uint32_t fbArg = 0, n33FbArg = 0;
    PE_parse_boot_argn("rednavi_fb", &fbArg, sizeof(fbArg));
    PE_parse_boot_argn("rednavi_navi33_fb", &n33FbArg, sizeof(n33FbArg));
    return fbArg == 1 || n33FbArg == 1;
}

// IOAccelDisplayPipeCapabilities and AccelCaps. The reference driver publishes them only after the heads are registered and the transactions can be served; start() used to do it, before
// any pipe existed (bit 5 of rednavi_accel2_exp moves it to the end of the display bring-up).
static void rnPublishCaps(IOService *a) {
    const rn_accel2::MetalGateDecision gateDecision = rnCheckNavi33MetalGate(gProv, nullptr, /*inProbe=*/false);
    if (rn_accel2::isMetalGateBlocked(gateDecision)) {
        rnRecordMetalGateBlocked(gProv, a, "rnPublishCaps()", gateDecision);
        return;
    }
    // A card that drives no display here (neither rednavi_fb=1 nor rednavi_navi33_fb=1: the tester's display is on another GPU) must not say it has a display pipe: WindowServer opens one for every
    // accelerator that does, and there is no framebuffer, scanout or timing behind it on such a card (the first run on a Navi 33 froze when the desktop appeared).
    if (!rnHasDisplayFb()) { rnNote("no rednavi_fb=1 or rednavi_navi33_fb=1: no display pipe capabilities published (headless card)"); return; }
    OSDictionary *caps = OSDictionary::withCapacity(2);
    if (caps) {
        caps->setObject("DisplayPipeSupported", kOSBooleanTrue);
        caps->setObject("TransactionsSupported", kOSBooleanTrue);
        a->setProperty("IOAccelDisplayPipeCapabilities", caps);
        caps->release();
    }
    OSNumber *ac = OSNumber::withNumber(15ULL, 32);
    if (ac) { a->setProperty("AccelCaps", ac); ac->release(); }
    rnNote("published IOAccelDisplayPipeCapabilities and AccelCaps 15");
    // Bit 6: what the reference driver sets at this point (IOGLBundleName) and a size the Intel accelerator publishes and the display code may read (VRAM,totalMB, in MB).
    if (accelExp() & 64) {
        a->setProperty("IOGLBundleName", "AppleMetalOpenGLRenderer");
        uint32_t vramMb = rnReadVramMB();
        if (vramMb) {
            OSNumber *vm = OSNumber::withNumber(static_cast<uint64_t>(vramMb), 32);
            if (vm) { a->setProperty("VRAM,totalMB", vm); vm->release(); }
            rnNote("published IOGLBundleName and VRAM,totalMB %u (rednavi_accel2_exp bit 6)", vramMb);
        } else {
            rnNote("published IOGLBundleName (no VRAM,totalMB from provider or probe, rednavi_accel2_exp bit 6)");
        }
    }
    // Bit 7 (128): opt-in IOGVA / VideoToolbox VCN 4.0 hardware decode capability advertisement.
    // Publish decode capabilities only when VCN firmware is actually ready, taking limits from
    // the shared Navi 33 decode table (ADA-050).
    if (accelExp() & 128) {
        bool vcnReady = false;
        if (IOService *probe = rnProbeService()) {
            if (OSObject *vcnObj = probe->copyProperty("navi33-vcn")) {
                if (OSDictionary *vcnDict = OSDynamicCast(OSDictionary, vcnObj)) {
                    if (OSNumber *okNum = OSDynamicCast(OSNumber, vcnDict->getObject("ok")))
                        vcnReady = (okNum->unsigned32BitValue() != 0);
                }
                vcnObj->release();
            }
        }
        const rn_navi33::AccelVideoAdvertisement adv = rn_navi33::accelVideoAdvertisement(vcnReady);
        a->setProperty("IOGVAHEVCDecode", adv.publishDecode ? kOSBooleanTrue : kOSBooleanFalse);
        a->setProperty("IOGVAXDecode", adv.publishDecode ? kOSBooleanTrue : kOSBooleanFalse);
        a->setProperty("IOGVAProRes", kOSBooleanFalse);
        a->setProperty("IOGVAHEVCEncode", adv.publishEncode ? kOSBooleanTrue : kOSBooleanFalse);
        a->setProperty("IOGVAVCN4Ready", adv.vcnReady ? kOSBooleanTrue : kOSBooleanFalse);
        if (adv.publishDecode) {
            if (OSDictionary *hevcCaps = OSDictionary::withCapacity(4)) {
                if (OSNumber *mw = OSNumber::withNumber(static_cast<uint64_t>(adv.maxDecodeWidth), 32)) { hevcCaps->setObject("MaxDecodeWidth", mw); mw->release(); }
                if (OSNumber *mh = OSNumber::withNumber(static_cast<uint64_t>(adv.maxDecodeHeight), 32)) { hevcCaps->setObject("MaxDecodeHeight", mh); mh->release(); }
                if (OSNumber *bd = OSNumber::withNumber(static_cast<uint64_t>(adv.maxBitDepth), 32)) { hevcCaps->setObject("MaxBitDepth", bd); bd->release(); }
                if (OSString *vv = OSString::withCString(adv.vcnVersion)) { hevcCaps->setObject("VCNVersion", vv); vv->release(); }
                a->setProperty("IOGVAHEVCDecodeCapabilities", hevcCaps);
                a->setProperty("IOAVDHEVCDecodeCapabilities", hevcCaps);
                hevcCaps->release();
            }
        } else {
            a->removeProperty("IOGVAHEVCDecodeCapabilities");
            a->removeProperty("IOAVDHEVCDecodeCapabilities");
        }
        if (adv.publishEncode) {
            if (OSDictionary *encCaps = OSDictionary::withCapacity(4)) {
                if (OSNumber *mw = OSNumber::withNumber(static_cast<uint64_t>(adv.maxEncodeWidth), 32)) { encCaps->setObject("MaxEncodeWidth", mw); mw->release(); }
                if (OSNumber *mh = OSNumber::withNumber(static_cast<uint64_t>(adv.maxEncodeHeight), 32)) { encCaps->setObject("MaxEncodeHeight", mh); mh->release(); }
                if (OSNumber *bd = OSNumber::withNumber(static_cast<uint64_t>(adv.maxBitDepth), 32)) { encCaps->setObject("MaxBitDepth", bd); bd->release(); }
                if (OSString *vv = OSString::withCString(adv.vcnVersion)) { encCaps->setObject("VCNVersion", vv); vv->release(); }
                a->setProperty("IOGVAHEVCEncodeCapabilities", encCaps);
                encCaps->release();
            }
        } else {
            a->removeProperty("IOGVAHEVCEncodeCapabilities");
        }
        rnNote("published IOGVA VCN 4.0 capabilities (vcnReady=%d dec=%d %ux%u enc=%d %ux%u, rednavi_accel2_exp bit 7)",
               (int)adv.vcnReady, (int)adv.publishDecode, adv.maxDecodeWidth, adv.maxDecodeHeight,
               (int)adv.publishEncode, adv.maxEncodeWidth, adv.maxEncodeHeight);
    }
}

// AppleGVA enumerates the accelerator, independently of Metal. This
// experiment is explicitly armed only for a paired VA bundle on a test boot.
// No decoder, HEVC plugin or other device is enabled by this switch.
static void rnPublishGVAEncoder(IOService *accel, rn_accel2::MetalGateDecision gate) {
    if (!accel || accel->getProperty("IOGVACodec")) return;
    // Only the separately staged test personality carries the marker.
    // An explicit zero boot argument always overrides the test default.
    uint32_t request = accel->getProperty("RedNaviVAEncodeTest") == kOSBooleanTrue ? 1u : 0u;
    PE_parse_boot_argn("rednavi_gva_encode", &request, sizeof(request));
    if (request != 1) return;
    OSNumber *metal = OSDynamicCast(OSNumber, accel->getProperty("RedNaviMetalGate"));
    if (!metal || metal->unsigned32BitValue() != 2) return;
    IOService *probe = rnProbeServiceQuiet();
    if (!probe || probe->getProvider() != gProv) return;
    OSObject *state = probe->copyProperty("navi33-vcn");
    if (!state) return;
    OSDictionary *vcn = OSDynamicCast(OSDictionary, state);
    auto value = [vcn](const char *key) -> uint32_t {
        OSNumber *n = vcn ? OSDynamicCast(OSNumber, vcn->getObject(key)) : nullptr;
        return n ? n->unsigned32BitValue() : 0;
    };
    const bool ready = rn_gva_can_publish(request, accelExp(), rnReadPciDeviceId(gProv),
        gate == rn_accel2::MetalGateDecision::Allow, value("ok"), value("vcn_major"),
        value("test_fence_expected"), value("test_fence_observed"));
    state->release();
    if (!ready || accel->getProperty("IODVDBundleName") || accel->getProperty("IOVARendererID") ||
        accel->getProperty("IOGVAH264EncodeCapabilities")) return;
    OSDictionary *caps = OSDictionary::withCapacity(2);
    OSNumber *rating = OSNumber::withNumber(350ULL, 32);
    OSNumber *quality = OSNumber::withNumber(50ULL, 32);
    bool published = caps && rating && quality && caps->setObject("VTRating", rating) &&
        caps->setObject("VTQualityRating", quality) &&
        accel->setProperty("IODVDBundleName", RN_GVA_NAME) &&
        accel->setProperty("IOVARendererID", static_cast<uint64_t>(RN_GVA_RENDERER), 32) &&
        accel->setProperty("IOGVAH264EncodeCapabilities", caps) &&
        accel->setProperty("IOGVACodec", RN_GVA_CODEC);
    if (caps) caps->release();
    if (quality) quality->release();
    if (rating) rating->release();
    if (!published) {
        accel->removeProperty("IOGVAH264EncodeCapabilities");
        accel->removeProperty("IOVARendererID");
        accel->removeProperty("IODVDBundleName");
    }
    rnNote("AppleGVA H.264 discovery experiment published=%d", (int)published);
}

static bool rnHeadless() {
    return !rnHasDisplayFb();
}

// The display bring-up, in a thread: not in start() or createDisplayPipe, which hold the family's locks while they run.
static void rnBringUp(thread_call_param_t, thread_call_param_t) {
        rnNote("display bring-up");
        const bool headless = rnHeadless();
        const rn_accel2::MetalGateDecision gateDecision = rnCheckNavi33MetalGate(gProv, nullptr, /*inProbe=*/false);
        if (rn_accel2::isMetalGateBlocked(gateDecision)) {
            rnRecordMetalGateBlocked(gProv, gSelf, "rnBringUp()", gateDecision);
            if (gUpLock) {
                IOLockLock(gUpLock);
                (void)gBringUp.finishRun(0u, headless);
                IOLockUnlock(gUpLock);
            }
            return;
        }
        static bool gfxCtrlAttached;
        if (!gfxCtrlAttached) { gfxCtrlAttached = true; attachGraphicsControl(); }
        // Early display attach may have preceded the VCN self-test in start().
        rnPublishGVAEncoder(gSelf, gateDecision);
        if (!gRegistered) { gSelf->registerService(); gRegistered = true; rnNote("registerService returned"); }
        // If the framebuffer attached before RedNaviAccel2::start() finished (e.g. Navi 33 rematch),
        // discover it from the PCI subtree now so head 0 is never left unpowered at the splash screen.
        if (!headless) {
            IOFramebuffer *curFb = nullptr;
            if (gUpLock) IOLockLock(gUpLock);
            curFb = gFb;
            if (gUpLock) IOLockUnlock(gUpLock);
            if (!curFb) {
                if (IOFramebuffer *found = rnFindFramebuffer()) {
                    rnRegisterFramebuffer(found, 0);
                }
            }
        }
        uint32_t pendingMask = 0;
        IOFramebuffer *fbSnap[rn_navi33::multipipe::kMaxPipes] {};
        uint32_t fbCountSnap = 0;
        IOFramebuffer *primaryFb = nullptr;
        if (gUpLock) IOLockLock(gUpLock);
        pendingMask = gBringUp.beginRun();
        primaryFb = gFb;
        fbCountSnap = gFbCount;
        for (uint32_t i = 0; i < rn_navi33::multipipe::kMaxPipes; i++) fbSnap[i] = gFbs[i];
        if (gUpLock) IOLockUnlock(gUpLock);

        uint32_t completedMask = 0;
        // The family made the display pipe when the framebuffer appeared (createDisplayPipe in the log) but the pipe is inactive ("isFramebufferActive" false) while the framebuffer
        // has not told the display machine it is powered on, and WindowServer's request for the pipe (client type 4) is refused until it is. RedNaviFB stays at power state 0
        // (no MaxPowerState in its IOPowerManagement: it never registers a power driver), so the notification is made here (rednavi_accel2_pipe=0 skips it).
        uint32_t pipe = 1;
        PE_parse_boot_argn("rednavi_accel2_pipe", &pipe, sizeof(pipe));
        // No framebuffer, no display pipe: every call below that reads the pipe (isFramebufferActive, getDisplayPipe(0)->...) dereferences null on a card that drives no display. The first
        // Navi 33 run panicked here, IOAccelDisplayPipe::isActive with this = 0 (2026-11-20, CR2 0x298).
        if (!primaryFb) rnNote("no framebuffer: display bring-up skipped (headless card)");
        if (pipe && gMachine && primaryFb) {
            RedNaviAccel2 *self = static_cast<RedNaviAccel2 *>(gSelf);
            if (pendingMask & 1u) {
                // The pipe of the display: the family makes it when the framebuffer of the card is opened. With no pipe
                // the family answers the questions about the head with a null pointer (the panic of 2026-11-15 22:02:
                // IOAccelDisplayPipe::isActive() with a null pipe, page fault at pipe+0x298), so the pipe is looked for
                // first, and when there is none the framebuffer of the card is looked for and given to the machine,
                // which makes the pipe.
                IOAccelDisplayPipe *p0 = gMachine->getDisplayPipe(0);
                if (!p0) {
                    gMachine->found_framebuffer(primaryFb);
                    p0 = gMachine->getDisplayPipe(0);
                    rnNote("the framebuffer %p was given to the display machine: pipe %p", (void *)primaryFb, (void *)p0);
                }
                if (!p0) {
                    rnNote("display machine: no display pipe and no framebuffer: the machine is left alone");
                } else {
                    rnNote("display machine before: framebuffers %u, pipe %p, active(0) %d, deferred(0) %d",
                           gMachine->getFramebufferCount(), (void *)p0, rnFramebufferActive(gMachine), rnDeferred(gMachine));
                    // The display machine starts with no framebuffer (count 0) and registers a head through found_framebuffer (it makes the pipe and fills its table); isFramebufferActive stays 0 until then.
                    self->dumpWords("machine before", gMachine, 376);
                    self->dumpWords("pipe before", p0, 792);
                    if (gMachine->getFramebufferCount() == 0) {
                        gMachine->found_framebuffer(primaryFb);
                        rnNote("found_framebuffer(%p) told to the display machine: framebuffers %u, active(0) %d",
                               (void *)primaryFb, gMachine->getFramebufferCount(), rnFramebufferActive(gMachine));
                    }
                    // Experiment 1: the family's own order after a head appears is display_mode_will_change, display_mode_did_change, then enableAccelerator (also after registerService).
                    rnFlags("before mode change", self, gMachine);
                    gMachine->display_mode_will_change(0);
                    rnFlags("after display_mode_will_change", self, gMachine);
                    gMachine->display_mode_did_change(0);
                    rnFlags("after display_mode_did_change", self, gMachine);
                    static_cast<IOGraphicsAccelerator2 *>(gSelf)->enableAccelerator();
                    rnFlags("after enableAccelerator", self, gMachine);
                    gMachine->framebuffer_did_power_on(0);
                    rnFlags("after framebuffer_did_power_on", self, gMachine);
                    rnNote("framebuffer_did_power_on(0) told to the display machine %p", (void *)gMachine);
                    rnNote("display machine after: active(0) %d, deferred(0) %d", rnFramebufferActive(gMachine), rnDeferred(gMachine));
                    // The pipe has its own hooks for the same event (IOAccelDisplayPipe virtual slots 304 framebuffer_did_power_on and 292 didPowerOn, docs/M6_ACCEL_ABI.md); the call goes through
                    // the vtable because the class is not declared here.
                    // Experiment (boot-arg rednavi_accel2_wsaa=1): the machine's own WindowServer-active transitions, in the order a framebuffer goes accelerated, the activity read after each.
                    uint32_t wsaa = 0;
                    PE_parse_boot_argn("rednavi_accel2_wsaa", &wsaa, sizeof(wsaa));
                    if (wsaa) {
                        for (int arg = 1; arg >= 0; arg--) {
                            gMachine->wsaa_will_enter_defer(0, arg);  rnNote("wsaa_will_enter_defer(0,%d): active %d deferred %d", arg, rnFramebufferActive(gMachine), rnDeferred(gMachine));
                            gMachine->wsaa_did_enter_defer(0, arg);   rnNote("wsaa_did_enter_defer(0,%d): active %d deferred %d", arg, rnFramebufferActive(gMachine), rnDeferred(gMachine));
                            gMachine->wsaa_will_exit_defer(0, arg);   rnNote("wsaa_will_exit_defer(0,%d): active %d deferred %d", arg, rnFramebufferActive(gMachine), rnDeferred(gMachine));
                            gMachine->wsaa_did_exit_defer(0, arg);    rnNote("wsaa_did_exit_defer(0,%d): active %d deferred %d", arg, rnFramebufferActive(gMachine), rnDeferred(gMachine));
                        }
                    }
                    IOAccelDisplayPipe *p = gMachine->getDisplayPipe(0);
                    rnNote("display pipe %p: machine active(0) %d", (void *)p, rnFramebufferActive(gMachine));
                    if (p) {
                        void **vt = *reinterpret_cast<void ***>(p);
                        reinterpret_cast<void (*)(void *)>(vt[304])(p);
                        rnNote("after pipe framebuffer_did_power_on: machine active(0) %d", rnFramebufferActive(gMachine));
                        reinterpret_cast<void (*)(void *)>(vt[292])(p);
                        rnNote("after pipe didPowerOn: machine active(0) %d", rnFramebufferActive(gMachine));
                        self->dumpWords("machine after", gMachine, 376);
                        self->dumpWords("pipe after", p, 792);
                    }
                    completedMask |= 1u;
                }
            }
            // Also power-on any additional heads (1..fbCountSnap-1) when multi-monitor is active.
            for (uint32_t hi = 1u; hi < fbCountSnap && hi < rn_navi33::multipipe::kMaxPipes; hi++) {
                if (!(pendingMask & (1u << hi)) || !fbSnap[hi]) continue;
                IOAccelDisplayPipe *ph = gMachine->getDisplayPipe(hi);
                if (!ph) {
                    gMachine->found_framebuffer(fbSnap[hi]);
                    ph = gMachine->getDisplayPipe(hi);
                }
                if (ph) {
                    gMachine->display_mode_will_change(hi);
                    gMachine->display_mode_did_change(hi);
                    gMachine->framebuffer_did_power_on(hi);
                    void **vth = *reinterpret_cast<void ***>(ph);
                    reinterpret_cast<void (*)(void *)>(vth[304])(ph);
                    reinterpret_cast<void (*)(void *)>(vth[292])(ph);
                    completedMask |= (1u << hi);
                    rnNote("multi-pipe head %u brought up (pipe %p)", hi, (void *)ph);
                }
            }
        }
        if (accelExp() & 32) rnPublishCaps(gSelf);
        // The boot-arg rednavi_accel2_force_ready=1 publishes the property the daemon waits for without a transaction: an experiment, to have
        // the window server restarted onto the accelerated path so that the log of the surface and of the pipe is written.
        uint32_t force = 0;
        PE_parse_boot_argn("rednavi_accel2_force_ready", &force, sizeof(force));
        if (force && gSelf) {
            gSelf->setProperty("rednavi-accel2-display-test-requested", kOSBooleanTrue);
            rnNote("display experiment requested (rednavi_accel2_force_ready); readiness waits for a copied frame");
        }
        bool reschedule = false;
        if (gUpLock) {
            IOLockLock(gUpLock);
            reschedule = gBringUp.finishRun(completedMask, headless);
            IOLockUnlock(gUpLock);
        }
        if (reschedule && gBringUpCall) {
            uint64_t deadline;
            clock_interval_to_deadline(1, NSEC_PER_MSEC, &deadline);
            thread_call_enter_delayed(gBringUpCall, deadline);
        }
}

// Schedules the display bring-up whenever the accelerator has started and at least one
// registered framebuffer head (or a headless bring-up) still needs power-on.
static void rnMaybeBringUp() {
    if (!gUpLock) return;
    const bool headless = rnHeadless();
    bool probeFb = false;
    IOLockLock(gUpLock);
    probeFb = gBringUp.started && !headless && gBringUp.registeredMask == 0u;
    IOLockUnlock(gUpLock);
    if (probeFb) {
        if (IOFramebuffer *found = rnFindFramebuffer()) {
            rnRegisterFramebuffer(found, 0);
        }
    }
    IOLockLock(gUpLock);
    const bool go = gBringUp.trySchedule(headless);
    if (go && !gBringUpCall) {
        gBringUpCall = thread_call_allocate(rnBringUp, nullptr);
        if (!gBringUpCall) {
            gBringUp.scheduled = false;
            IOLockUnlock(gUpLock);
            rnNote("no thread call for the bring-up");
            return;
        }
    }
    thread_call_t call = go ? gBringUpCall : nullptr;
    IOLockUnlock(gUpLock);
    if (!call) return;
    uint32_t delay = 1;
    PE_parse_boot_argn("rednavi_accel2_delay", &delay, sizeof(delay));
    // 1 ms when no delay is asked: only to leave createDisplayPipe, which is still returning to the family when it calls this.
    uint64_t deadline;
    if (delay) clock_interval_to_deadline(delay, NSEC_PER_SEC, &deadline);
    else clock_interval_to_deadline(1, NSEC_PER_MSEC, &deadline);
    thread_call_enter_delayed(call, deadline);
    rnNote("bring-up in %u ms", delay ? delay * 1000 : 1);
}

// The family's start() builds everything but does not register the service (the node stayed !registered and Metal saw no device), which the Intel subclass presumably does
// after it; stage 3 and up do it here.
bool RedNaviAccel2::start(IOService *provider) {
    uint32_t stream = 1, pciID = 0;
    pciID = rnReadPciDeviceId(provider);
    PE_parse_boot_argn("rednavi_accel2_wc", &stream, sizeof(stream));
    gStreamScanout = version_major >= 24 && pciID == 0x7480 && stream == 1;
    gPextPacking = gStreamScanout && rn_scanout::preferPextPacking();
    uint32_t delta = 0;
    gDeltaScanout = gStreamScanout &&
        PE_parse_boot_argn("rednavi_accel2_delta", &delta, sizeof(delta)) && delta == 1;
    PE_parse_boot_argn("rednavi_accel2_submit", &gSubmitMode, sizeof(gSubmitMode));
    // The probe kext brings the card up inside its own start() (PSP, SMU, GC, the queues) and registers its service at the very end. On the RX 7600 (2026-11-21), with this kext
    // installed, the probe's graphics ring was never executed (gfx-test ok 0, its scratch register never written, the MES graphics queue at step 4, so RADV saw no graphics queue);
    // on the same machine without this kext the same boot gave ok 1 and the queue at step 7. The family's start runs on another thread while the probe is still working on the
    // card. Waiting for the probe to finish (kext 0.0.3) did not change it: the next boot with the wait (the log shows it waited) gave ok 0 again, so this kext's start is not the cause.
    // So the wait is off by default: the accelerator starts and registers at once, and WindowServer (which starts a few seconds into the boot and decides once whether Metal can composite)
    // finds it. The compute connection waits for the probe instead (newUserClient). Boot-arg rednavi_accel2_wait=1 brings the old wait back.
    uint32_t waitProbe = 0;
    PE_parse_boot_argn("rednavi_accel2_wait", &waitProbe, sizeof(waitProbe));
    if (waitProbe) {
        OSDictionary *match = IOService::serviceMatching("RedNaviProbe");
        IOService *probeSvc = match ? IOService::waitForMatchingService(match, 600ULL * 1000000000ULL) : nullptr;   // the 7800 XT bring-up takes minutes; bounded so a missing probe does not block for ever
        if (match) match->release();
        rnNote("waited for the probe: %s", probeSvc ? "registered" : "not found within 600 s");
        if (probeSvc) probeSvc->release();
    }
    const rn_accel2::MetalGateDecision startGate = rnCheckNavi33MetalGate(provider, nullptr, /*inProbe=*/false);
    if (rn_accel2::isMetalGateBlocked(startGate)) {
        rnRecordMetalGateBlocked(provider, this, "start()", startGate);
        return false;
    }
    bool ok = IOGraphicsAccelerator2::start(provider);
    rnNote("family start -> %s", ok ? "true" : "false");
    if (!ok || gStage < 3) return ok;
    // What the Intel accelerator publishes and the family leaves to the subclass (docs/M6_ACCELERATOR_STUDY.md, section 3): WindowServer looks for the display pipe of each
    // framebuffer through these ("Unable to find display pipe for IOFB service" otherwise, and the display has no Metal composite destination). Boot-arg rednavi_accel2_pipe=0 leaves them out.
    uint32_t pipe = 1;
    PE_parse_boot_argn("rednavi_accel2_pipe", &pipe, sizeof(pipe));
    if (pipe && !(accelExp() & 32)) rnPublishCaps(this);
    // The display bring-up (registerService and the display machine's notifications) runs as soon as both halves exist: this start() and the framebuffer's display pipe
    // (createDisplayPipe), so the accelerator is registered the moment the card and its display are ready and WindowServer, which decides once whether Metal can composite, finds it.
    // A card with no display here (no rednavi_fb=1) has no framebuffer to wait for. Boot-arg rednavi_accel2_delay=<seconds> still adds a fixed wait (debugging: a panic after the
    // registration then comes when SSH is up).
    gSelf = this;
    retain();
    setProperty("rednavi-accel2-framebuffer-bytes", gExtraStores.framebuffer.bytes, 64);
    setProperty("rednavi-accel2-rejected-bytes", gExtraStores.rejected.bytes, 64);
    // Publish rednavi_mtl_gate to the IORegistry entry so sandboxed Metal
    // clients that cannot read kern.bootargs via sysctl still honor it.
    // Defaults to global Metal (2) unless explicitly overridden (0 = off, 1 = allowlist).
    uint32_t gateArg = 2;
    PE_parse_boot_argn("rednavi_mtl_gate", &gateArg, sizeof(gateArg));
    if (gateArg <= 2) {
        setProperty("RedNaviMetalGate", gateArg, 32);
    }
    if (gateArg == 2) rnPublishGVAEncoder(this, startGate);
    // Registered now, not after the display bring-up: the Metal plug-in and WindowServer need the accelerator to exist from the first seconds of the boot. Nothing it serves needs the
    // display machine until a framebuffer appears, and the compute connection waits for the probe.
    uint32_t delayArg = 1;
    PE_parse_boot_argn("rednavi_accel2_delay", &delayArg, sizeof(delayArg));
    if (!delayArg) { registerService(); gRegistered = true; rnNote("registerService called"); }
    if (gUpLock) {
        IOLockLock(gUpLock);
        gBringUp.markStarted();
        IOLockUnlock(gUpLock);
    }
    rnNote("started");
    rnMaybeBringUp();
    return ok;
}

IOReturn RedNaviAccel2::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) {
    // Allow sandboxed processes (whose MACF profile permits iokit-connection "IOAccelerator"
    // but denies direct IOServiceOpen on RedNaviProbe) to open RedNavi's GPU/control user client
    // attached to RedNaviAccel2.
    if ((type == 0x524e0000u || type == 0x524e0001u) && handler) {
        IOService *probe = rnProbeService();
        if (!probe) return kIOReturnNotReady;
        struct {
            IOService *provider;
            task_t owningTask;
            void *securityID;
            UInt32 type;
            IOUserClient **handler;
        } req = { this, owningTask, securityID, type, handler };
        IOReturn brc = probe->callPlatformFunction("rednavi-open-bridge-client", false, &req, nullptr, nullptr, nullptr);
        if (brc == kIOReturnSuccess) rnKickUsageSync();
        return brc;
    }
    IOReturn r;
    if (type == kRNComputeClientType && handler) {
        // The compute connection of the Metal plug-in and RADV, made by the probe. The probe's own class (IOAccelRedNaviClient) is not one a sandboxed process may open: the system
        // graphics sandbox profile allows iokit-open-user-client for IOAccelerator services (iokit-connection "IOAccelerator"), and this service is one. So the plug-in opens this
        // service with this type and the probe hands back its client. The probe still decides who may have one (administrator, or rednavi_uc_anyone=1).
        // The probe is another client of the same PCI device. Found by walking the device's clients: only calls that the probe kext already links are used here (an unresolved
        // symbol in this kext freezes the boot), so no serviceMatching or copyMatchingService.
        // The accelerator registers before the probe has finished the card, and WindowServer opens this at the start of the boot: wait for the probe (bounded) only if not already registered.
        IOService *probe = rnProbeService();
        if (!probe) {
            if (OSDictionary *match = IOService::serviceMatching("RedNaviProbe")) {
                IOService *ready = IOService::waitForMatchingService(match, 120ULL * 1000000000ULL);
                match->release();
                if (ready) ready->release();
            }
            probe = rnProbeService();
        }
        if (probe) {
            probe->retain();
        } else {
            OSIterator *it = gProv ? gProv->getClientIterator() : nullptr;
            if (it) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *c = OSDynamicCast(IOService, o);
                    if (c && !strcmp(c->getMetaClass()->getClassName(), "RedNaviProbe")) { probe = c; probe->retain(); break; }
                }
                it->release();
            }
        }
        r = kIOReturnNotReady;
        if (probe) {
            // Route through the unified bridge-open path so the client attaches once
            // directly to this accelerator and retains its probe owner (ADA-045).
            struct {
                IOService *provider;
                task_t owningTask;
                void *securityID;
                UInt32 type;
                IOUserClient **handler;
            } req = { this, owningTask, securityID, 0x524e0000u, handler };
            r = probe->callPlatformFunction("rednavi-open-bridge-client", false, &req, nullptr, nullptr, nullptr);
            probe->release();
        }
        rnNote("compute client for task %p -> 0x%x", (void *)owningTask, (unsigned)r);
        return r;
    }
    if (type == 4 && gStage >= 3 && handler) {
        // Client type 4 is the display pipe. The family's newUserClient has no case for it (the dtrace of 2026-11-06: it counts the process's clients and answers kIOReturnUnsupported), so the
        // accelerator's own subclass makes it, as the Intel and AMD ones do: an IOAccelDisplayPipeUserClient2, init, attach, start. WindowServer then selects the pipe with its
        // set_pipe_index method. Since the pipe is active (pipe+0x298 = 1) the family makes the client itself, as the reference driver relies on: this hand-made one is only built with
        // the boot-arg rednavi_accel2_pipe_hand=1 (it was the default while the family refused type 4 for an inactive pipe; WindowServer closed it at once, 2026-11-07).
        uint32_t hand = 1;
        PE_parse_boot_argn("rednavi_accel2_pipe_hand", &hand, sizeof(hand));
        r = kIOReturnUnsupported;
        if (!hand) r = IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, properties, handler);
        else {
            const OSSymbol *sym = OSSymbol::withCString("IOAccelDisplayPipeUserClient2");
            const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
            if (sym) sym->release();
            OSObject *o = mc ? mc->alloc() : nullptr;
            IOAccelDisplayPipeUserClient2 *uc = o ? static_cast<IOAccelDisplayPipeUserClient2 *>(OSDynamicCast(IOUserClient, o)) : nullptr;
            if (uc) {
                bool ok = uc->init(nullptr, owningTask);
                rnNote("display pipe client %p: init -> %d", (void *)uc, ok);
                ok = ok && uc->attach(this);
                rnNote("display pipe client: attach -> %d", ok);
                ok = ok && uc->start(this);
                rnNote("display pipe client: start -> %d", ok);
                rnNote("display pipe client: retain count %d", uc->getRetainCount());
                // The client is made by hand, so the family never wired it to the pipe, and the transaction of the
                // display never reached the pipe (the log says so: no validateTransaction, no performTransaction). The
                // words of the client are looked at to see whether it holds the pipe, the accelerator and the
                // framebuffer, and where. The pipe is at +232 (the offset the fbt probe of 2026-11-06 read it from).
                {
                    IOAccelDisplayPipe *p0 = gMachine ? gMachine->getDisplayPipe(0) : nullptr;
                    uint32_t bytes = mc ? mc->getClassSize() : 0;
                    uint64_t *w = reinterpret_cast<uint64_t *>(uc);
                    rnNote("display pipe client %p: %u bytes; the pipe %p, the accelerator %p, the framebuffer %p",
                           (void *)uc, bytes, (void *)p0, (void *)this, (void *)gFb);
                    for (uint32_t i = 0; i * 8 < bytes; i++)
                        for (int k = 0; k < 3; k++) {
                            const uint64_t want = k == 0 ? reinterpret_cast<uint64_t>(p0)
                                           : (k == 1 ? reinterpret_cast<uint64_t>(this) : reinterpret_cast<uint64_t>(gFb));
                            if (want && w[i] == want)
                                rnNote("display pipe client %p: the word %u (+0x%x) holds the %s", (void *)uc, i, i * 8,
                                       k == 0 ? "pipe" : (k == 1 ? "accelerator" : "framebuffer"));
                        }
                    // The pipe of the client is at +0xe8 and the family puts it there itself: IOAccelDisplayPipeUserClient2::setPipeIndex
                    // takes the pipe from the display machine (IOAccelDisplayMachine::getDisplayPipe: the array at
                    // machine+0x88+index*8, the count of the pipes at machine+0x108) and writes it into the client. A pipe
                    // written into the client by hand is of no use and is not harmless: before it replaces the pointer the
                    // family detaches the client that pipe holds and calls into that pipe, and the pipe it holds may be one
                    // that was freed (the panic of 2026-11-17: a page fault at 0x20 in setPipeIndex, the pointer was not
                    // null but the object it pointed at was). The write is gone.
                    rnNote("display pipe client %p: the pipe is at +0xe8 and the family sets it from the display machine", (void *)uc);
                }
                // The kernel panicked when WindowServer died and the client was stopped: "A kext releasing a(n) IOAccelDisplayPipeUserClient2 has corrupted the registry" (OSObject.cpp:224,
                // IOService::actionStop, 2026-11-07): the family's stop releases the client once more than this hand-over leaves it holding. One extra retain here (a leak of one object per
                // open, the price of an experiment) tells whether that is the difference; rednavi_accel2_pipe_retain=0 leaves it out.
                uint32_t extra = 1;
                PE_parse_boot_argn("rednavi_accel2_pipe_retain", &extra, sizeof(extra));
                if (ok && extra) uc->retain();
                if (ok) {
                    *handler = uc; r = kIOReturnSuccess;
                }
                else { uc->detach(this); uc->release(); r = kIOReturnError; }
            } else if (o) o->release();
        }
        // Record the kernel-verified display-pipe owner task on the probe so
        // direct scanout lease acquisition requires an explicit display role (ADA-057).
        if (r == kIOReturnSuccess && owningTask != TASK_NULL) {
            if (IOService *probe = rnProbeService()) {
                probe->callPlatformFunction("rednavi-set-display-owner", false, owningTask, nullptr, nullptr, nullptr);
            }
        }
    } else
        r = IOGraphicsAccelerator2::newUserClient(owningTask, securityID, type, properties, handler);
    static uint32_t seen;
    if (seen < 200) {                                  // the log keeps 256 lines: the first clients are enough
        seen++;
        rnNote("newUserClient(type %u, properties %p) -> 0x%x, client %p (%s)", (unsigned)type, properties, (unsigned)r, handler ? (void *)*handler : nullptr, handler && *handler ? (*handler)->getMetaClass()->getClassName() : "-");
    }
    return r;
}

bool RedNaviAccel2::configIsHeadless() {
    bool fam = IOGraphicsAccelerator2::configIsHeadless();
    uint32_t keep = 0;
    PE_parse_boot_argn("rednavi_accel2_headless", &keep, sizeof(keep));
    rnNote("configIsHeadless: family says %d, answering %d", (int)fam, keep ? (int)fam : 0);
    return keep ? fam : false;
}

void *RedNaviAccel2::newDisplayPipe() {
    // Boot-arg rednavi_accel2_legacy_pipe=1 hands the family an IOAccelLegacyDisplayPipe (896 bytes, a family class: the scanout and "accelerator backed" side of the pipe) instead of what the
    // family's own newDisplayPipe makes; the class of what it makes is logged. The measurement of 2026-11-07: the family stores the accelerator at +0x88, the display machine at +0x90
    // and the framebuffer at +0x98 of whichever pipe it is given. The family's own factory is NOT called when the legacy pipe is asked for and the object it makes is never released here:
    // an uninitialised pipe panics in IOAccelDisplayPipe::free (releaseLiveTransaction reads a null member; the first version of this did that, 2026-11-07).
    uint32_t ours = 1;
    PE_parse_boot_argn("rednavi_accel2_pipe_class", &ours, sizeof(ours));
    if (ours) {
        RedNaviDisplayPipe *rp = OSTypeAlloc(RedNaviDisplayPipe);
        rnNote("newDisplayPipe -> %p (RedNaviDisplayPipe, %u bytes)", (void *)rp, (unsigned)sizeof(RedNaviDisplayPipe));
        return rp;
    }
    uint32_t legacy = 0;
    PE_parse_boot_argn("rednavi_accel2_legacy_pipe", &legacy, sizeof(legacy));
    if (legacy) {
        void *p = allocByName("newDisplayPipe", "IOAccelLegacyDisplayPipe");
        OSObject *po = static_cast<OSObject *>(p);
        rnNote("newDisplayPipe -> %p (IOAccelLegacyDisplayPipe by name), class %s", p, po ? po->getMetaClass()->getClassName() : "-");
        return p;
    }
    void *p = IOGraphicsAccelerator2::newDisplayPipe();
    OSObject *po = static_cast<OSObject *>(p);
    rnNote("newDisplayPipe -> %p (family), class %s", p, po ? po->getMetaClass()->getClassName() : "-");
    if (!p) {
        p = allocByName("newDisplayPipe", "IOAccelDisplayPipe");
        rnNote("newDisplayPipe -> %p (IOAccelDisplayPipe by name)", p);
    }
    return p;
}
void *RedNaviAccel2::createDisplayPipe(IOFramebuffer *fb, unsigned int index) {
    rnNote("createDisplayPipe(%p %s, %u)", (void *)fb, fb ? fb->getName() : "-", index);
    if (fb) rnRegisterFramebuffer(fb, index);
    void *r = IOGraphicsAccelerator2::createDisplayPipe(fb, index);
    rnNote("createDisplayPipe -> %p", r);
    // The family keeps the pipe in the display machine: the array is at machine+0x88+index*8 and the count of the pipes at
    // machine+0x108 (the family's own getDisplayPipe and getFramebufferCount). The pipe it hands to the window server comes
    // from there, in IOAccelDisplayPipeUserClient2::setPipeIndex, so it has to be the pipe that was made here and it has to
    // be alive: a pipe that was freed leaves a pointer whose first word is zero and the family dereferences it (the kernel
    // panicked with a page fault at 0x20 in setPipeIndex on 2026-11-17). The pipe is held here, so that it cannot go away
    // under the machine while the machine still points at it.
    if (gMachine) {
        unsigned int count = gMachine->getFramebufferCount();
        IOAccelDisplayPipe *held = gMachine->getDisplayPipe(index);
        rnNote("the machine holds %u pipe(s); the pipe at index %u is %p (the one made here: %p)", count, index, (void *)held, r);
        if (held && held != r) rnNote("the pipe the machine holds is not the one made here");
        if (held) { held->retain(); rnNote("the pipe %p is held by the kext", (void *)held); }
    }
    if (r) rnMaybeBringUp();
    // Measurement: where, in the pipe object (792 bytes for IOAccelDisplayPipe, 896 for the legacy one), the family keeps the framebuffer, the display machine and the accelerator.
    if (r) {
        const uint64_t *w = static_cast<const uint64_t *>(r);
        const uint64_t want[3] = {reinterpret_cast<uint64_t>(fb), reinterpret_cast<uint64_t>(gMachine), reinterpret_cast<uint64_t>(this)};
        static const char *const nm[3] = {"framebuffer", "display machine", "accelerator"};
        for (uint32_t i = 0; i < 112; i++)
            for (int k = 0; k < 3; k++)
                if (want[k] && w[i] == want[k]) rnNote("pipe %p +0x%x holds the %s", r, i * 8, nm[k]);
        rnNote("pipe words +0x70: %llx %llx %llx %llx %llx %llx %llx %llx", w[14], w[15], w[16], w[17], w[18], w[19], w[20], w[21]);
        rnNote("pipe words +0xb0: %llx %llx %llx %llx %llx %llx %llx %llx", w[22], w[23], w[24], w[25], w[26], w[27], w[28], w[29]);
    }
    return r;
}

void *RedNaviAccel2::getStampMemory(unsigned int *size) {
    rnNote("getStampMemory(size %p)", size);
    if (gStage < 2) return nullptr;
    IOBufferMemoryDescriptor *d = rnStampDesc();
    // The size told to the family is NOT the length of the buffer: with 0x10000 (the buffer's length) IOAccelDeviceCreateWithAPIProperty read past the end of the mapping,
    // with 0x108 it ran to the end and the device was created (observed 2026-11-04 with the one-process harness, tools/mtl_init_harness.m; 0x108 is also the number
    // Intel's reply of selector 2 has at +8). 0x108 is 64 stamps of 4 bytes plus 8. rednavi_accel2_stampreport=<hex> overrides it.
    uint32_t reported = 0x108;
    PE_parse_boot_argn("rednavi_accel2_stampreport", &reported, sizeof(reported));
    if (size) *size = reported;
    rnNote("getStampMemory -> descriptor %p (bytes %p)", (void *)d, rnStampPage());
    return d;
}

void *RedNaviAccel2::newEventMachine() {
    if (gStage < 2) { rnNote("newEventMachine called (stage %u: refused)", gStage); return nullptr; }
    RedNaviEventMachine *m = OSTypeAlloc(RedNaviEventMachine);
    rnNote("newEventMachine: RedNaviEventMachine size %u -> %p", (unsigned)sizeof(RedNaviEventMachine), (void *)m);
    return m;
}
// The task (a GPU address space with the allocators that hand out its addresses). The family does not initialise what these two factories return: an uninitialised task
// panicked in IOAccelSharedUserClient2::sharedStop -> IOAccelTask::prune_orphaned_mappings (a null accelerator pointer, a read at +0xc78 of it, 2026-11-04), and the Intel
// subclass of IOAccelTask overrides neither init nor anything but free, so the factory is where init(accelerator, n, allocators) is called. What the unsigned int means
// is not known (a count or a kind); the allocators are four ranges of 1 TB of GPU virtual address space, none of this is used yet.
void *RedNaviAccel2::makeTask(const char *hook, unsigned int n) {
    if (gStage < 2) { rnNote("%s called (stage %u: refused)", hook, gStage); return nullptr; }
    IOAccelTask *t = OSTypeAlloc(IOAccelTask);
    if (!t) { rnNote("%s: no memory", hook); return nullptr; }
    IORangeAllocator *ra[4] = {};
    for (int i = 0; i < 4; i++) { ra[i] = IORangeAllocator::withRange((1ULL << 40) - 1, 0x1000, 0, 0); if (ra[i] && (accelExp() & 1)) ra[i]->allocateRange(0, 0x100000); }
    // Initialised at every stage: left uninitialised at stage 2 it panicked as soon as any shared client was closed (IOAccelSharedUserClient2::sharedStop ->
    // IOAccelTask::prune_orphaned_mappings, 2026-11-04, 22 s after boot); at stage 3 the same init ran for hours of boots without a panic.
    bool ok = t->init(this, n, ra);
    rnNote("%s: IOAccelTask %p, init(%p, %u, allocators) -> %s", hook, (void *)t, (void *)this, n, ok ? "true" : "false");
    return t;
}
void *RedNaviAccel2::createUserGPUTask() { return makeTask("createUserGPUTask", 1); }
// The unsigned int is the number of allocators the task copies (IOAccelTask::init loops over it; slot i of the allocator table is read by IOAccelTask::allocate with the index in
// the memory map). The kernel task had 0 and panicked in allocate (null allocator, 2026-11-07) as soon as the framebuffer resource was prepared: it gets all four.
void *RedNaviAccel2::createKernelGPUTask() { return makeTask("createKernelGPUTask", 4); }
void *RedNaviAccel2::newDisplayMachine() {
    if (gStage < 2) { rnNote("newDisplayMachine called (stage %u: refused)", gStage); return nullptr; }
    RedNaviDisplayMachine *m = OSTypeAlloc(RedNaviDisplayMachine);
    gMachine = m;
    rnNote("newDisplayMachine: RedNaviDisplayMachine size %u -> %p", (unsigned)sizeof(RedNaviDisplayMachine), (void *)m);
    return m;
}
void *RedNaviAccel2::newGLContext() { return allocStub<RedNaviGLContext2>("newGLContext"); }
void *RedNaviAccel2::newCLContext() { return allocByName("newCLContext", "IOAccelCLContext2"); }
void *RedNaviAccel2::newSurface() { return allocStub<RedNaviSurface>("newSurface"); }
void *RedNaviAccel2::new2DContext() { return allocStub<RedNavi2DContext2>("new2DContext"); }
void *RedNaviAccel2::newVideoContext() { return allocByName("newVideoContext", "IOAccelVideoContext2"); }
void *RedNaviAccel2::newSysMemory() {
    void *p = OSTypeAlloc(RedNaviSysMemory);
    rnNote("newSysMemory: RedNaviSysMemory %p", p);
    return p;
}
void *RedNaviAccel2::newVidMemory() { return allocStub<RedNaviVidMemory>("newVidMemory"); }
void *RedNaviAccel2::newResource() { return allocStub<RedNaviResource2>("newResource"); }
void *RedNaviAccel2::newStatistics() {
    if (gStage < 2) { rnNote("newStatistics called (stage %u: refused)", gStage); return nullptr; }
    uint32_t statsArg = 1;
    PE_parse_boot_argn("rednavi_accel2_stats", &statsArg, sizeof(statsArg));
    if (!statsArg) {
        rnNote("newStatistics: family default (rednavi_accel2_stats=0)");
        return IOGraphicsAccelerator2::newStatistics();
    }
    RedNaviStatistics2 *s = OSTypeAlloc(RedNaviStatistics2);
    rnNote("newStatistics: RedNaviStatistics2 size %u -> %p", (unsigned)sizeof(RedNaviStatistics2), (void *)s);
    return s;
}
void *RedNaviAccel2::newMemoryMap() { return allocStub<RedNaviMemoryMap>("newMemoryMap"); }

void RedNaviAccel2::populateAccelConfig(IOAccelConfig *cfg) {
    rnNote("populateAccelConfig(%p)", cfg);
    if (gStage < 2) return;
    // The structure's size is unknown; 64 bytes is a read that stays inside any plausible one, to see whether the family pre-fills it.
    if (cfg) dumpWords("IOAccelConfig", cfg, 64);
    // Bit 4 of rednavi_accel2_exp: the fields the reference driver writes (read from its code, unverified here): AccelCaps, limits, texture size, feature masks. +0x00 (a class name
    // pointer) and +0x08 (flags) are left as the family filled them. Only when the whole 0x70 bytes lie in one page (the structure's size is the reference's).
    if (cfg && (accelExp() & 16) && (reinterpret_cast<uintptr_t>(cfg) & 0xfff) + 0x70 <= 0x1000) {
        uint8_t *c = reinterpret_cast<uint8_t *>(cfg);
        *reinterpret_cast<uint32_t *>(c + 0x0c) = 15;
        *reinterpret_cast<uint32_t *>(c + 0x18) = 8;
        *reinterpret_cast<uint32_t *>(c + 0x28) = 1;
        *reinterpret_cast<uint32_t *>(c + 0x30) = 0x40004000;
        *reinterpret_cast<uint32_t *>(c + 0x34) = 0x8000;
        *reinterpret_cast<uint32_t *>(c + 0x38) = 0x8000;
        c[0x44] = 0; c[0x46] = 1; c[0x47] = 1;
        *reinterpret_cast<uint64_t *>(c + 0x48) = 0x0000001F0000000FULL;
        *reinterpret_cast<uint64_t *>(c + 0x50) = 0x7FFFFFFF0000001FULL;
        *reinterpret_cast<uint64_t *>(c + 0x58) = 0x0000000C00000000ULL;
        *reinterpret_cast<uint32_t *>(c + 0x64) = 0x4B;
        rnNote("IOAccelConfig filled as the reference driver does (rednavi_accel2_exp bit 4)");
    }
    // Experiment knob: boot-arg rednavi_accel2_cfg=<offset>=<value>,<offset>=<value>... (hexadecimal, 32-bit values, offsets multiple of 4 below 0x40, the part that was read).
    // Default when neither bit 4 nor rednavi_accel2_cfg is set: +0x30 = 0x40004000.
    char spec[128];
    if (cfg && PE_parse_boot_argn("rednavi_accel2_cfg", spec, sizeof(spec))) {
        uint32_t *w = reinterpret_cast<uint32_t *>(cfg);
        for (const char *p = spec; *p;) {
            uint64_t off = 0, val = 0;
            if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
            for (; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); p++) off = off * 16 + (*p <= '9' ? *p - '0' : *p - 'a' + 10);
            if (*p == '=') p++;
            if (*p == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
            for (; (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'); p++) val = val * 16 + (*p <= '9' ? *p - '0' : *p - 'a' + 10);
            if (*p == ',') p++;
            if (off < 0x40 && !(off & 3)) { w[off / 4] = static_cast<uint32_t>(val); rnNote("IOAccelConfig +0x%x = 0x%x (rednavi_accel2_cfg)", (unsigned)off, (unsigned)val); }
            else rnNote("IOAccelConfig: offset 0x%x refused", (unsigned)off);
            if (!*p) break;
        }
        dumpWords("IOAccelConfig after", cfg, 64);
    } else if (cfg && !(accelExp() & 16) && (reinterpret_cast<uintptr_t>(cfg) & 0xfff) + 0x34 <= 0x1000) {
        reinterpret_cast<uint32_t *>(cfg)[0x30 / 4] = 0x40004000u;
        rnNote("IOAccelConfig +0x30 = 0x40004000 (default)");
    }
}

bool RedNaviAccel2::configureDevice(IOPCIDevice *pci) {
    rnNote("configureDevice(%s)", pci ? pci->getName() : "?");
    return gStage >= 2;
}

bool RedNaviAccel2::teardownDevice(IOPCIDevice *pci) {
    rnNote("teardownDevice(%s)", pci ? pci->getName() : "?");
    releaseScanoutMaps();
    return gStage >= 2;
}
