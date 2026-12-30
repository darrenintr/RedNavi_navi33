// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Helemen7 and RedNavi contributors

// RedNaviFB: IOFramebuffer on top of the DCN scanout the probe brings up.
//
// The display hardware is lit by RedNaviProbe (linear XRGB8888). This class tells WindowServer where the surface
// is: an aperture over BAR0, which macOS maps as 256 MB, so the surface lives in the first 256 MB of VRAM. It lists
// the modes of the monitor's EDID (fb-modes, published by the probe) and a mode change is a platform function call
// to the probe ("rednavi-set-mode"), which reprograms the pipe. The cursor is the DCN cursor plane (the probe's platform functions "rednavi-cursor-image" and
// "rednavi-cursor-state"; boot-arg rednavi_hwcursor=0 keeps the software cursor). There is no gamma; the vertical
// blank source behind bit 4 of rednavi_fb_exp is a timer or the opt-in DCN IRQ with timer fallback.
// The firmware boot framebuffer (IONDRVFramebuffer) on the same PCI device would be listed by macOS as a
// second display (see docs/DP_BRINGUP.md); it is removed by default (rednavi_kill_boot_fb, mode 4 below; =0 keeps it). IOFramebuffer::terminate panics
// inside Apple's AppleUpstreamUserClient, so the removal bypasses it.
//
// This is a separate kext because IOGraphicsFamily sits in the system kernel collection and OpenCore can only
// link injected kexts against the boot collection. It matches the property RedNaviProbe sets after the replay
// (rednavi-fb-ready, only with the boot-arg rednavi_fb=1) and reads the surface location from the same node.

#include <stdarg.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IOGraphicsInterfaceTypes.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include "navi33_fb.h"
#include "navi33_cursor.h"
#include "navi33_dcn_vbl_irq.h"
#include "rn_dcn_scanout.h"
#include "rn_fb_interrupts.h"
#include "rn_fb_attr_policy.h"

#define kRNFbMaxModes 64

// The layout of a mode of the mode list is the one the probe writes (RedNavi/navi33_fb.h), so that the two
// kexts cannot drift apart.
typedef rn_navi33::fb::Mode RNFbMode;

// Experiments that can be switched without reinstalling the kext: boot-arg rednavi_fb_exp=<bit mask> (the boot-args line has a 1024 character limit, one mask is shorter than one name
// each). Bit 0: getTimingInfoForDisplayMode, bit 1: connectFlags, bit 2: IOFBDependentID/Index (also rednavi_fb_dependent=1), bit 3: the attribute answers of the reference
// driver ('wsrv' 1, power through handleEvent, colour and display attributes of the connection), bit 4: vertical blank interrupts with a timer synchronized to DCN when available, bit 5: getVRAMRange gives the
// whole aperture and setApertureEnable succeeds.
static uint32_t fbExp() {
    static uint32_t v = 24u, read = 0;
    if (!read) { read = 1; PE_parse_boot_argn("rednavi_fb_exp", &v, sizeof(v)); }
    return v;
}
// The class name has to contain "AMD": CoreDisplay classifies the GPU of a framebuffer by substrings of its class name (Intel, AMD, AppleParavirt, NVDA); any other name counts as an unknown
// vendor, GetSystemGPUVendors then finds no GPU it knows and CoreDisplay does not use IOPresentment (the display surface has no IOSurface and WindowServer composes in software).
class AMDRedNaviFB : public IOFramebuffer {
    OSDeclareDefaultStructors(AMDRedNaviFB)

    uint64_t scanoutPhys {0};          // CPU physical address of the surface (BAR0 + offset)
    uint32_t fbWidth {1920}, fbHeight {1080}, fbPitch {7680}, fbRefresh {60};   // the mode on the wire

    RNFbMode modes[kRNFbMaxModes] {};
    bool modeHiDpi[kRNFbMaxModes] {};  // true for synthetic 2x HiDPI scaled modes (nominal w/2 x h/2)
    uint32_t modeCount {0};
    uint32_t pipeIndex {0};            // DCN display pipe index (from provider "fb-pipe-index", default 0)
    IOIndex curDepth {0};              // 0 = 8-bpc (IO32BitDirectPixels), 1 = 10-bpc (kIO30BitDirectPixels)
    uint32_t gammaUpdates {0};
    uint32_t ghostTries {0};
    uint32_t pmTries {0};
    bool ghostGone {false};
    bool hasModeTimings {false};
    rn_mode singleTiming {}; // validated fb-timing when no per-mode table exists
    bool displayConnected {true};
    uint32_t lastHpdGen {0};
    uint32_t hpdNotifications {0};
    uint32_t curMode {0};              // index into modes[]; the mode id WindowServer sees is index + 1
    uint32_t defaultMode {0};          // preferred / startup mode index (carries kDisplayModeDefaultFlag)

    static uint32_t pitchBytes(uint32_t w) { return ((w + 63u) & ~63u) * 4u; }       // matches rn_pitch_pixels in the probe

    // Diagnostics, published as the fb-diag property: what WindowServer asks and whether the surface changes.
    IOTimerEventSource *diagTimer {nullptr};
    IOTimerEventSource *vblTimer {nullptr};                          // fallback / watchdog timer at display rate while registrations exist (bit 4)
    rn_navi33::dcn_vbl_irq::TimestampSlot vblTimeSlot {};            // lock-free seqlock for getVBLTime()
    rn_navi33::dcn_vbl_irq::Watchdog vblWatchdog {};                 // guarded by vblStateLock
    IOLock *vblStateLock {nullptr};                                  // leaf lock guarding vblWatchdog and writers to vblTimeSlot
    uint32_t vblHwMode {0};                                          // 0=timer-only, 1=VUPDATE_NO_LOCK, 2=VSTARTUP
    uint32_t vblHwGateReason {0};
    bool vblHwRegistered {false};
    uint64_t vblPeriodNs {rn_navi33::dcn_vbl_irq::kDefaultPeriodNs};
    uint64_t vblDeadline {0};
    uint32_t vblTicks {0};
    uint32_t vblHardwareSamples {0};
    bool vblDisplayAwake {true};
    rn_fb_attr::State attrState {};
    rn_fb::InterruptTable<IOFBInterruptProc, OSObject *> interrupts;
    IOLock *interruptLock {nullptr};
    uint32_t vblRegistered {0};        // registrations of the vertical blank type; written under interruptLock, read atomically
    uint32_t vblDeliveries {0};        // procedures called on VBL (hardware IRQ or timer fallback)

    static uint64_t uptimeNs(uint64_t *outAbs = nullptr) {
        uint64_t abs = 0, ns = 0;
        clock_get_uptime(&abs);
        absolutetime_to_nanoseconds(abs, &ns);
        if (outAbs) *outAbs = abs;
        return ns;
    }

    uint64_t nominalVBlankPeriodNs() const {
        return __atomic_load_n(&vblPeriodNs, __ATOMIC_ACQUIRE);
    }

    // Cache the period at registration and modeset, outside the timer and IRQ
    // paths. A missed position sample must not switch the clock to integer Hz.
    void updateVBlankPeriod(IOService *probe, uint64_t measuredNs) {
        using rn_navi33::dcn_vbl_irq::normalizePeriodNs;
        if (normalizePeriodNs(measuredNs) != measuredNs) {
            const RNFbMode &mode = modes[curMode];
            const void *raw = &singleTiming;
            OSObject *property = nullptr;
            if (!singleTiming.pclk_khz && probe) {
                property = probe->copyProperty("fb-mode-timings");
                if (OSData *table = OSDynamicCast(OSData, property)) {
                    if (mode.probeIndex < table->getLength() / sizeof(rn_mode))
                        raw = static_cast<const uint8_t *>(table->getBytesNoCopy()) +
                              static_cast<size_t>(mode.probeIndex) * sizeof(rn_mode);
                }
            }
            measuredNs = rn_navi33::fb::modePeriodNs(mode, raw, sizeof(rn_mode), fbRefresh);
            if (property) property->release();
        }
        __atomic_store_n(&vblPeriodNs, normalizePeriodNs(measuredNs), __ATOMIC_RELEASE);
    }

    void deliverVBlankCallbacks() {
        if (!interruptLock) return;
        typedef rn_fb::InterruptTable<IOFBInterruptProc, OSObject *> FBInterrupts;
        FBInterrupts::Entry pending[FBInterrupts::kCapacity];
        IOLockLock(interruptLock);
        const unsigned count = interrupts.snapshot(kIOFBVBLInterruptType, pending);
        IOLockUnlock(interruptLock);
        // Bit 6 (64) opts into honouring setInterruptState(kDisabledInterruptState) on VBL entries;
        // default keeps delivering all registrations so IOAccelDisplayPipe stays at full refresh.
        const bool honorState = (fbExp() & 64u) != 0u;
        unsigned deliveries = 0u;
        for (unsigned i = 0; i < count; i++) {
            if (honorState && !pending[i].enabled) continue;
            pending[i].proc(pending[i].target, pending[i].ref);
            deliveries++;
        }
        if (deliveries) {
            __atomic_fetch_add(&vblDeliveries, deliveries, __ATOMIC_RELAXED);
            const uint32_t ticks = __atomic_add_fetch(&vblTicks, 1u, __ATOMIC_RELAXED);
            if (ticks == 1 || ticks % 3600 == 0)
                IOLog("RedNaviFB: vertical blank tick %u (hw_mode=%u, pipe=%u)\n", ticks, vblHwMode, pipeIndex);
        }
    }

    static void hardwareVBlankTrampoline(void *ctx, uint64_t timestampAbs, uint64_t timestampNs, uint64_t periodNs) {
        if (ctx) static_cast<AMDRedNaviFB *>(ctx)->onHardwareVBlank(timestampAbs, timestampNs, periodNs);
    }

    // Invoked on RedNaviProbe's navi33IrqWorkLoop when DCN 3.2.1 OTG0 VBlank
    // arrives via the OSSSYS IH ring. Never acquires fbWorkLoop or sleeps.
    void onHardwareVBlank(uint64_t timestampAbs, uint64_t timestampNs, uint64_t periodNs) {
        if (!vblStateLock) return;
        const uint64_t nominalNs = periodNs ? rn_navi33::dcn_vbl_irq::normalizePeriodNs(periodNs) : nominalVBlankPeriodNs();
        uint64_t periodAbs = 0;
        nanoseconds_to_absolutetime(nominalNs, &periodAbs);

        IOLockLock(vblStateLock);
        const rn_navi33::dcn_vbl_irq::HwAction act = vblWatchdog.onHardwareVBlank(timestampNs, nominalNs);
        if (act == rn_navi33::dcn_vbl_irq::HwAction::Deliver)
            vblTimeSlot.store(timestampAbs, periodAbs);
        IOLockUnlock(vblStateLock);

        if (act == rn_navi33::dcn_vbl_irq::HwAction::Deliver)
            deliverVBlankCallbacks();
    }

    void registerHardwareVBlank(IOService *probe) {
        if (!probe || !vblStateLock || vblHwRegistered) return;
        rn_navi33::dcn_vbl_irq::Registration reg{};
        reg.callback = &AMDRedNaviFB::hardwareVBlankTrampoline;
        reg.context = this;
        const IOReturn rc = probe->callPlatformFunction("rednavi-dcn-vbl-register", false, &reg, nullptr, nullptr, nullptr);
        updateVBlankPeriod(probe, rc == kIOReturnSuccess ? reg.framePeriodNs : 0);
        if (rc != kIOReturnSuccess) return;
        vblHwRegistered = true;
        vblHwMode = reg.activeMode;
        vblHwGateReason = reg.gateReason;
        const uint64_t nowNs = uptimeNs();
        const uint64_t periodNs = nominalVBlankPeriodNs();
        IOLockLock(vblStateLock);
        if (vblHwMode != 0u) vblWatchdog.arm(nowNs, periodNs);
        else vblWatchdog.disarm(periodNs);
        IOLockUnlock(vblStateLock);
        if (vblHwMode != 0u)
            IOLog("RedNaviFB: hardware DCN OTG0 VBlank IRQ enabled (mode=%u, period=%llu ns)\n",
                  vblHwMode, (unsigned long long)periodNs);
    }

    void notifyHardwareVblPower(bool awake) {
        if (!vblHwRegistered) return;
        uint32_t activeMode = 0;
        uint64_t periodNs = 0;
        if (IOService *probe = getProvider())
            probe->callPlatformFunction("rednavi-dcn-vbl-power", false,
                                        awake ? reinterpret_cast<void *>(1) : nullptr,
                                        &activeMode, &periodNs, nullptr);
        vblHwMode = activeMode;
        if (periodNs) updateVBlankPeriod(getProvider(), periodNs);
        const uint64_t nowNs = uptimeNs();
        const uint64_t nominalNs = nominalVBlankPeriodNs();
        if (vblStateLock) {
            IOLockLock(vblStateLock);
            if (awake && activeMode != 0u) vblWatchdog.arm(nowNs, nominalNs);
            else vblWatchdog.disarm(nominalNs);
            IOLockUnlock(vblStateLock);
        }
    }

    void syncHardwareVBlankAfterModeChange(IOService *probe) {
        if (!vblStateLock || !vblTimer) return;
        uint32_t activeMode = 0;
        uint64_t periodNs = 0;
        if (vblHwRegistered && probe) {
            const bool awake = __atomic_load_n(&vblDisplayAwake, __ATOMIC_RELAXED);
            probe->callPlatformFunction("rednavi-dcn-vbl-power", false,
                                        awake ? reinterpret_cast<void *>(1) : nullptr,
                                        &activeMode, &periodNs, nullptr);
            vblHwMode = activeMode;
        }
        updateVBlankPeriod(probe, periodNs);
        const uint64_t nowNs = uptimeNs();
        const uint64_t nominalNs = nominalVBlankPeriodNs();
        IOLockLock(vblStateLock);
        vblWatchdog.onModeChange(nowNs, nominalNs, activeMode != 0u);
        IOLockUnlock(vblStateLock);
        __atomic_store_n(&vblDeadline, 0ull, __ATOMIC_RELAXED);
        scheduleVBlank();
    }

    void publishVblIrqTelemetry() {
        if (!vblStateLock) return;
        rn_navi33::dcn_vbl_irq::Telemetry t{};
        IOLockLock(vblStateLock);
        t = vblWatchdog.telemetry();
        IOLockUnlock(vblStateLock);
        OSDictionary *d = OSDictionary::withCapacity(20);
        if (!d) return;
        auto put32 = [&](const char *k, uint32_t val) {
            OSNumber *n = OSNumber::withNumber(val, 32);
            if (n) { d->setObject(k, n); n->release(); }
        };
        auto put64 = [&](const char *k, uint64_t val) {
            OSNumber *n = OSNumber::withNumber(val, 64);
            if (n) { d->setObject(k, n); n->release(); }
        };
        put32("mode", vblHwMode);
        put32("state", static_cast<uint32_t>(t.state));
        put32("gate_reason", vblHwGateReason);
        put32("hw_vbl_irqs", t.hwVblIrqs);
        put32("hw_vbl_deliveries", t.hwVblDeliveries);
        put32("timer_fallbacks", t.timerFallbacks);
        put32("hw_recoveries", t.hwRecoveries);
        put32("hw_suppressed_overlaps", t.hwSuppressedOverlaps);
        put64("last_vbl_ns", t.lastVblNs);
        put64("period_ns", t.periodNs);
        put64("last_interval_ns", t.lastIntervalNs);
        put64("min_interval_ns", t.minIntervalNs);
        put64("max_interval_ns", t.maxIntervalNs);
        put32("jitter_lt_100us", t.jitterHist[0]);
        put32("jitter_100_250us", t.jitterHist[1]);
        put32("jitter_250_500us", t.jitterHist[2]);
        put32("jitter_500_1000us", t.jitterHist[3]);
        put32("jitter_1_2ms", t.jitterHist[4]);
        put32("jitter_ge_2ms", t.jitterHist[5]);
        setProperty("fb-vbl-irq", d);
        d->release();
        if (vblHwRegistered) {
            if (IOService *probe = getProvider())
                probe->callPlatformFunction("rednavi-dcn-vbl-publish", false, nullptr, nullptr, nullptr, nullptr);
        }
    }

    void scheduleVBlank() {
        uint64_t delayNs = 0, periodNs = nominalVBlankPeriodNs();
        IOService *probe = getProvider();
        // Without a registered PM driver, getPowerState() remains zero even
        // while CoreDisplay is presenting. Follow its framebuffer power calls.
        if (probe && __atomic_load_n(&vblRegistered, __ATOMIC_RELAXED) != 0 && __atomic_load_n(&vblDisplayAwake, __ATOMIC_RELAXED) &&
            (!pmregOn() || getPowerState() >= 2)) {
            uint64_t sampleDelay = 0, samplePeriod = 0;
            if (probe->callPlatformFunction("rednavi-dcn-vblank-phase", false, &sampleDelay, &samplePeriod,
                                            nullptr, nullptr) == kIOReturnSuccess &&
                sampleDelay && sampleDelay <= samplePeriod &&
                rn_navi33::dcn_vbl_irq::normalizePeriodNs(samplePeriod) == samplePeriod) {
                delayNs = sampleDelay;
                if (samplePeriod != periodNs) {
                    periodNs = samplePeriod;
                    __atomic_store_n(&vblPeriodNs, periodNs, __ATOMIC_RELEASE);
                }
            }
        }
        uint64_t now = 0, period = 0, delay = 0, correction = 0;
        clock_get_uptime(&now);
        nanoseconds_to_absolutetime(periodNs, &period);
        if (delayNs) {
            vblHardwareSamples++;
            nanoseconds_to_absolutetime(delayNs, &delay);
            nanoseconds_to_absolutetime(2000000ull, &correction);
        }
        const uint64_t previous = __atomic_load_n(&vblDeadline, __ATOMIC_RELAXED);
        const uint64_t next = rn_dcn_scanout::nextVBlankDeadline(now, previous, period, delay, correction);
        __atomic_store_n(&vblDeadline, next, __ATOMIC_RELAXED);
        vblTimer->wakeAtTime(next);
    }
    IOMemoryMap *diagMap {nullptr};
    uint32_t calls[8] {};              // 0 aperture, 1 setAttr, 2 getAttr, 3 setConnAttr, 4 getConnAttr, 5 setMode, 6 cursor, 7 other
    uint32_t attrLog[16] {};           // ring of "kind << 28 | low 28 bits of selector"; selectors are fourcc, see attrRaw
    uint32_t attrRaw[16] {};
    uint32_t attrPos {0};
    bool diagDirty {true};

    void note(unsigned kind, uint32_t sel) {
        calls[kind]++;
        attrLog[attrPos & 15] = kind;
        attrRaw[attrPos & 15] = sel;
        attrPos++;
        // Do not call publishDiag() inline on hot cursor/attribute paths:
        // setCursorState() fires at 125-1000 Hz on the same IOWorkLoop as
        // vblTimer, and publishDiag() reads uncached BAR0 pixels and writes
        // IORegistry. Let the 1 Hz diagTimer publish accumulated counts.
        diagDirty = true;
    }

    // The mode path. CoreDisplay asks the framebuffer for the mode of the display and gets nothing back: its own log
    // says "Failed to obtain mode info from IOFBGetDisplayModeInformation()" and then sets the mode to 0 (2026-11-17),
    // and the family publishes the framebuffer's configuration with a refresh of 0 Hz. Every call of this group is
    // recorded here, with what was answered, and published as the property "fb-mode-log" (read with ioreg).
    static const unsigned kRNFbModeLog = 48;
    uint32_t modeLog[kRNFbModeLog][8] {};
    uint32_t modePos {0};

    void noteMode(uint32_t code, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t r) {
        uint32_t *e = modeLog[modePos % kRNFbModeLog];
        e[0] = code; e[1] = a0; e[2] = a1; e[3] = a2; e[4] = a3; e[5] = a4; e[6] = a5; e[7] = r;
        modePos++;
        publishDiag();
    }

    void publishDiag() {
        uint32_t px[16] = {};
        uint32_t sum = 0;
        if (diagMap) {
            volatile uint32_t *fb = reinterpret_cast<volatile uint32_t *>(diagMap->getVirtualAddress());
            for (unsigned i = 0; i < 16; i++) {
                unsigned y = (8 + i * 64) % fbHeight, x = (100 + i * 100) % fbWidth;
                px[i] = fb[y * (fbPitch / 4) + x];
                sum = sum * 31 + px[i];
            }
        }
        OSDictionary *d = OSDictionary::withCapacity(8);
        if (!d) return;
        OSData *c = OSData::withBytes(calls, sizeof(calls));
        OSData *a = OSData::withBytes(attrRaw, sizeof(attrRaw));
        OSData *k = OSData::withBytes(attrLog, sizeof(attrLog));
        OSData *p = OSData::withBytes(px, sizeof(px));
        OSNumber *h = OSNumber::withNumber(sum, 32);
        OSNumber *n = OSNumber::withNumber(attrPos, 32);
        OSData *ml = OSData::withBytes(modeLog, sizeof(modeLog));
        OSNumber *mc = OSNumber::withNumber(modePos, 32);
        if (c && a && k && p && h && n && ml && mc) {
            d->setObject("calls", c); d->setObject("attr-sel", a); d->setObject("attr-kind", k);
            d->setObject("pixels", p); d->setObject("hash", h); d->setObject("count", n);
            d->setObject("mode-log", ml); d->setObject("mode-count", mc);
            setProperty("fb-diag", d);
        }
        if (c) c->release();
        if (a) a->release();
        if (k) k->release();
        if (p) p->release();
        if (h) h->release();
        if (n) n->release();
        if (ml) ml->release();
        if (mc) mc->release();
        d->release();
        diagDirty = false;
    }

    static bool readNumber(IOService *svc, const char *key, uint64_t *out) {
        OSNumber *n = OSDynamicCast(OSNumber, svc->getProperty(key));
        if (!n) return false;
        *out = n->unsigned64BitValue();
        return true;
    }

    // The firmware's framebuffer (GOP/VESA) sits on the same PCI device as an IONDRVFramebuffer. Left alone, macOS lists it as
    // a second display, makes it the main one and puts the desktop on it, where the monitor does not show it.
    // Returns how many it asked to terminate. The boot framebuffer is registered a little after this kext starts, so the timer
    // calls this again every second until it has been found.
    // rednavi_kill_boot_fb=2: leave the stock framebuffer alone (terminating it panics) and terminate only the IODisplayConnect
    // it published for its one mode, which is what macOS turns into the second display. Same-provider framebuffers other than
    // this one are the stock one.
    unsigned removeBootDisplayConnect(IOService *pci) {
        OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        unsigned fbs = 0, asked = 0;
        if (it) {
            OSObject *o;
            while ((o = it->getNextObject())) {
                IOService *fb = OSDynamicCast(IOService, o);
                if (!fb || fb == this || fb->getProvider() != pci) continue;
                fbs++;
                OSIterator *kids = fb->getChildIterator(gIOServicePlane);
                if (!kids) continue;
                OSObject *k;
                while ((k = kids->getNextObject())) {
                    IOService *kid = OSDynamicCast(IOService, k);
                    if (kid && kid->metaCast("IODisplayConnect")) {
                        IOLog("RedNaviFB: terminating the display connect of the stock framebuffer\n");
                        if (kid->terminate()) asked++;
                    }
                }
                kids->release();
            }
            it->release();
        }
        if (match) match->release();
        char msg[64];
        snprintf(msg, sizeof(msg), "try %u: stock framebuffers %u, display connects terminated %u", ghostTries, fbs, asked);
        OSString *str = OSString::withCString(msg);
        if (str && (asked || ghostTries % 30 == 0)) setProperty("boot-fb-removal", str);
        if (str) str->release();
        return asked;
    }

    // What the panic report of 2026-10-29 and 2026-11-05 show, and what IOGraphics' source says (IOFramebuffer::terminate): the override calls IOService::terminate first, which
    // starts tearing down the framebuffer's children (among them its AppleUpstreamUserClientDriver), and only then delivers kIOFBNotifyTerminated to the registered notifiers. The
    // notifier of that driver is still registered, its target is gone, and fbNotificationOccurred dereferences null. Terminating the child first (mode 3) did not help: the same crash,
    // so the registration outlives the driver. Modes 4 to 6 call IOService::terminate directly, which skips the override and with it the notification:
    //   4 = IOService::terminate(kIOServiceRequired)   5 = the AppleUpstreamUserClientDriver first, then 4   6 = 4 with kIOServiceSynchronous
    // The panic report of 2026-10-29 (earlier, mode 1):: IOFramebuffer::terminate delivers kIOFBNotifyTerminated, and AppleUpstreamUserClientDriver::fbNotificationOccurred
    // of the stock framebuffer's own AppleUpstreamUserClientDriver child dereferences a null pointer (CR2 0, 0x1e bytes into the function). It is the termination notification
    // that crashes, not the removal of the display. rednavi_kill_boot_fb=3 terminates that child first, so that nothing is registered for the notification when the framebuffer goes.
    unsigned terminateUpstreamClients(IOService *fb) {
        OSArray *victims = OSArray::withCapacity(2);
        OSIterator *kids = fb->getChildIterator(gIOServicePlane);
        if (kids && victims) {
            OSObject *k;
            while ((k = kids->getNextObject())) {
                IOService *kid = OSDynamicCast(IOService, k);
                if (kid && strcmp(kid->getMetaClass()->getClassName(), "AppleUpstreamUserClientDriver") == 0) victims->setObject(kid);
            }
        }
        if (kids) kids->release();
        unsigned done = 0;
        for (unsigned i = 0; victims && i < victims->getCount(); i++) {
            IOService *kid = OSDynamicCast(IOService, victims->getObject(i));
            if (!kid) continue;
            IOLog("RedNaviFB: terminating the stock framebuffer's AppleUpstreamUserClientDriver first\n");
            if (kid->terminate(kIOServiceRequired | kIOServiceSynchronous)) done++;
        }
        if (victims) victims->release();
        return done;
    }

    unsigned removeBootFramebuffer(IOService *probe) {
        // On by default, in mode 4 (verified on macOS 15.8.2: one display, no panic, the accelerator registers as before). Terminating the stock IOFramebuffer through
        // IOFramebuffer::terminate (mode 1, also 3) makes IOGraphics notify AppleUpstreamUserClient, which dereferences a null pointer in fbNotificationOccurred and panics.
        // rednavi_kill_boot_fb=0 keeps the firmware framebuffer (it is then a second display); 2 = only its display connect (the second display stays), 3 = its
        // AppleUpstreamUserClientDriver first and then IOFramebuffer::terminate (panics too), 4 = IOService::terminate (the default), 5 = 3's first step and then 4, 6 = 4 synchronous.
        uint32_t kill = 4;
        PE_parse_boot_argn("rednavi_kill_boot_fb", &kill, sizeof(kill));
        if (!kill) return 0;
        IOService *pci = probe ? probe->getProvider() : nullptr;
        if (!pci) return 0;
        // The framebuffer slot of this card is ours (checkpoint 0.0.117): the framebuffer of the system was
        // never created, and there is nothing to remove.
        if (pci->getProperty("rednavi-fb-slot")) {
            setProperty("boot-fb-removal", "the framebuffer slot of this card is ours, there is nothing to remove");
            return 0;
        }
        if (kill == 2) return removeBootDisplayConnect(pci);
        OSDictionary *match = IOService::serviceMatching("IONDRVFramebuffer");
        OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
        unsigned found = 0, asked = 0, other = 0;
        if (it) {
            OSObject *o;
            while ((o = it->getNextObject())) {
                IOService *svc = OSDynamicCast(IOService, o);
                if (!svc) continue;
                found++;
                if (svc->getProvider() == pci) {
                    if (kill == 3) {
                        const unsigned n = terminateUpstreamClients(svc);
                        OSNumber *cn = OSNumber::withNumber(n, 32);
                        if (cn) { setProperty("boot-fb-upstream-clients-terminated", cn); cn->release(); }
                    }
                    if (kill == 5) terminateUpstreamClients(svc);
                    IOLog("RedNaviFB: terminating the firmware boot framebuffer (mode %u)\n", kill);
                    bool ok;
                    if (kill == 4 || kill == 5) ok = svc->IOService::terminate(kIOServiceRequired);                      // not IOFramebuffer::terminate: no kIOFBNotifyTerminated
                    else if (kill == 6) ok = svc->IOService::terminate(kIOServiceRequired | kIOServiceSynchronous);
                    else ok = svc->terminate(kIOServiceRequired);
                    if (ok) asked++;     // required: the clients (WindowServer) must let go
                } else {
                    other++;
                }
            }
            it->release();
        }
        if (match) match->release();
        char msg[64];
        snprintf(msg, sizeof(msg), "try %u: found %u, terminate accepted for %u, other provider %u", ghostTries, found, asked, other);
        OSString *str = OSString::withCString(msg);
        if (str && (asked || ghostTries % 30 == 0)) setProperty("boot-fb-removal", str);
        if (str) str->release();
        return asked;
    }

    void reloadFromProvider(IOService *provider) {
        if (!provider) return;
        uint64_t v = 0;
        if (readNumber(provider, "fb-scanout-phys", &v)) scanoutPhys = v;
        if (readNumber(provider, "fb-width", &v)) fbWidth = static_cast<uint32_t>(v);
        if (readNumber(provider, "fb-height", &v)) fbHeight = static_cast<uint32_t>(v);
        if (readNumber(provider, "fb-pitch", &v)) fbPitch = static_cast<uint32_t>(v);
        if (readNumber(provider, "fb-refresh", &v)) fbRefresh = static_cast<uint32_t>(v);
        if (readNumber(provider, "navi33-hpd-connected", &v)) displayConnected = (v != 0);
        if (readNumber(provider, "navi33-hpd-gen", &v)) lastHpdGen = static_cast<uint32_t>(v);
        uint64_t curIndex = 0;
        readNumber(provider, "fb-current-mode", &curIndex);
        modeCount = 0;
        curMode = 0;
        memset(modeHiDpi, 0, sizeof(modeHiDpi));
        OSData *list = OSDynamicCast(OSData, provider->getProperty("fb-modes"));
        if (list) {
            modeCount = static_cast<uint32_t>(list->getLength() / sizeof(RNFbMode));
            if (modeCount > kRNFbMaxModes) modeCount = kRNFbMaxModes;
            memcpy(modes, list->getBytesNoCopy(), modeCount * sizeof(RNFbMode));
            for (uint32_t i = 0; i < modeCount; i++) if (modes[i].probeIndex == curIndex) curMode = i;
        }
        if (modeCount == 0) {
            modes[0] = {fbWidth, fbHeight, fbRefresh, 0};
            modeCount = 1;
        }
        // Opt-in HiDPI 2x scaled modes (rednavi_fb_hidpi=1): for native modes >= 2560x1440,
        // append a logical half-resolution mode backed by the same full-resolution scanout.
        uint32_t hidpiArg = 0;
        if (PE_parse_boot_argn("rednavi_fb_hidpi", &hidpiArg, sizeof(hidpiArg)) && hidpiArg == 1u) {
            const uint32_t nativeCount = modeCount;
            for (uint32_t i = 0; i < nativeCount && modeCount < kRNFbMaxModes; i++) {
                if (modes[i].w >= 2560u && modes[i].h >= 1440u) {
                    modes[modeCount] = modes[i];
                    modeHiDpi[modeCount] = true;
                    modeCount++;
                }
            }
        }
        defaultMode = curMode;
        hasModeTimings = false;
        if (OSData *mt = OSDynamicCast(OSData, provider->getProperty("fb-mode-timings"))) {
            const size_t nTimings = mt->getLength() / sizeof(rn_mode);
            hasModeTimings = nTimings > 0;
            const uint8_t *raw = static_cast<const uint8_t *>(mt->getBytesNoCopy());
            for (uint32_t i = 0; i < modeCount; i++) {
                if (modes[i].probeIndex < nTimings) {
                    rn_mode rm;
                    memcpy(&rm, raw + static_cast<size_t>(modes[i].probeIndex) * sizeof(rn_mode), sizeof(rm));
                    if (rm.preferred) { defaultMode = i; break; }
                }
            }
        }
        // The upstream GOP probe only publishes fb-timing. Latch it before
        // IOFramebuffer::start builds its mode list, and clear it on hotplug.
        singleTiming = {};
        if (!hasModeTimings && modeCount == 1 && curIndex == modes[0].probeIndex) {
            OSObject *property = provider->copyProperty("fb-timing");
            if (OSData *wire = OSDynamicCast(OSData, property))
                hasModeTimings = rn_navi33::fb::wireTiming(wire->getBytesNoCopy(), wire->getLength(),
                                                          modes[0], singleTiming);
            if (property) property->release();
        }
        if (diagMap) { diagMap->release(); diagMap = nullptr; }
        if (scanoutPhys && fbPitch && fbHeight) {
            IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(scanoutPhys, fbPitch * fbHeight, kIODirectionInOut);
            if (md) { diagMap = md->map(kIOMapInhibitCache); md->release(); }
        }
        syncHardwareVBlankAfterModeChange(provider);
    }

    void deliverConnectInterrupt() {
        if (!interruptLock) return;
        typedef rn_fb::InterruptTable<IOFBInterruptProc, OSObject *> FBInterrupts;
        FBInterrupts::Entry pending[FBInterrupts::kCapacity];
        IOLockLock(interruptLock);
        const unsigned deliveries = interrupts.snapshot(kIOFBConnectInterruptType, pending);
        IOLockUnlock(interruptLock);
        for (unsigned i = 0; i < deliveries; i++)
            pending[i].proc(pending[i].target, pending[i].ref);
        hpdNotifications++;
        setProperty("rednavi-hpd-notifications", hpdNotifications, 32);
        setProperty("rednavi-hpd-connected", displayConnected ? 1u : 0u, 32);
        IOLog("RedNaviFB: hotplug event gen=%u connected=%u (delivered to %u handlers, %u modes)\n",
              lastHpdGen, displayConnected ? 1u : 0u, deliveries, modeCount);
    }

public:
    IOReturn callPlatformFunction(const OSSymbol *name, bool waitForFunction,
                                  void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE {
        if (name && name->isEqualTo("rednavi-hpd-changed")) {
            lastHpdGen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p1));
            displayConnected = (p2 != nullptr);
            reloadFromProvider(getProvider());
            deliverConnectInterrupt();
            return kIOReturnSuccess;
        }
        return IOFramebuffer::callPlatformFunction(name, waitForFunction, p1, p2, p3, p4);
    }

    bool start(IOService *provider) APPLE_KEXT_OVERRIDE {
        if (!interruptLock) interruptLock = IOLockAlloc();
        if (!vblStateLock) vblStateLock = IOLockAlloc();
        if (!interruptLock || !vblStateLock) {
            IOLog("RedNaviFB: no lock for the interrupt table\n");
            return false;
        }
        if (!readNumber(provider, "fb-scanout-phys", &scanoutPhys)) {
            IOLog("RedNaviFB: provider has no fb-scanout-phys\n");
            return false;
        }
        uint64_t pIdx = 0;
        if (readNumber(provider, "fb-pipe-index", &pIdx) && pIdx < 4u)
            pipeIndex = static_cast<uint32_t>(pIdx);
        reloadFromProvider(provider);
        removeBootFramebuffer(provider);
        {   // CoreDisplay maps a framebuffer to a GPU pipe by this property (a real AppleIntelFramebuffer has 0 here for its first display; 0xffff for an offline one): without it WindowServer logs
            // "Unable to find display pipe for IOFB service" and its Metal compositor has no destination for the display ("Unsupported sw composite destination").
            const uint32_t pipe = pipeIndex;
            OSData *pd = OSData::withBytes(&pipe, sizeof(pipe));
            if (pd) { setProperty("AAPL,DisplayPipe", pd); pd->release(); }
        }
        {   // A real framebuffer names the controller it depends on and its head: AppleIntelFramebuffer@0..2 all have the registry ID of one AppleIntelFramebufferController as IOFBDependentID and
            // 0, 1, 2 as IOFBDependentIndex (dev Mac, 2026-11-07). Here the object above is the probe. Boot-arg rednavi_fb_dependent=1.
            uint32_t dep = 0;
            PE_parse_boot_argn("rednavi_fb_dependent", &dep, sizeof(dep));
            if (provider) {    // always, like the reference driver (rednavi_fb_dependent and bit 2 are no longer needed)
                OSNumber *di = OSNumber::withNumber(static_cast<uint64_t>(pipeIndex), 32);
                OSNumber *dn = OSNumber::withNumber(provider->getRegistryEntryID(), 64);
                if (di) { setProperty("IOFBDependentIndex", di); di->release(); }
                if (dn) { setProperty("IOFBDependentID", dn); dn->release(); }
            }
        }
        if (!IOFramebuffer::start(provider)) return false;
        if (pmregOn()) {
            // No power driver is registered for this framebuffer (IOPowerManagement has no MaxPowerState, CurrentPowerState stays 0, changePowerStateTo does nothing), so the accelerator's
            // display machine never sees it powered on. Two states: off, and on (usable, powered). Boot-arg rednavi_fb_pmreg=1.
            static IOPMPowerState states[2] = {
                {kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
                {kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
            };
            IOReturn pr = registerPowerDriver(this, states, 2);
            OSNumber *rn = OSNumber::withNumber(static_cast<uint64_t>(static_cast<uint32_t>(pr)), 32);
            if (rn) { setProperty("pm-register-result", rn); rn->release(); }
        }
        return true;
    }

    void stop(IOService *provider) APPLE_KEXT_OVERRIDE {
        // Unregister and drain any in-flight hardware VBL callback before
        // removing timers or tearing down framebuffer state (prevents UAF).
        if (vblHwRegistered) {
            vblHwRegistered = false;
            if (IOService *probe = getProvider())
                probe->callPlatformFunction("rednavi-dcn-vbl-unregister", false, this, nullptr, nullptr, nullptr);
            if (vblStateLock) {
                IOLockLock(vblStateLock);
                vblWatchdog.disarm();
                IOLockUnlock(vblStateLock);
            }
        }
        if (diagTimer) { diagTimer->cancelTimeout(); getWorkLoop()->removeEventSource(diagTimer); diagTimer->release(); diagTimer = nullptr; }
        if (vblTimer) { vblTimer->cancelTimeout(); getWorkLoop()->removeEventSource(vblTimer); vblTimer->release(); vblTimer = nullptr; }
        if (diagMap) { diagMap->release(); diagMap = nullptr; }
        IOFramebuffer::stop(provider);
    }

    void free() APPLE_KEXT_OVERRIDE {
        if (cursorBuf) { IOFree(cursorBuf, cursorBufBytes); cursorBuf = nullptr; cursorBufBytes = 0; }
        if (vblStateLock) { IOLockFree(vblStateLock); vblStateLock = nullptr; }
        if (interruptLock) { IOLockFree(interruptLock); interruptLock = nullptr; }
        IOFramebuffer::free();
    }

    // Every distinct (kind, selector) WindowServer uses on the framebuffer with the last answer and value, published as attr-table (24 bytes each: kind, selector, result, count, value):
    // the 16-entry ring of fb-diag only keeps the last calls. Selectors are four characters, read in memory order (the bytes "dpac" are the number 0x63617064).
    struct AttrRec { uint32_t kind, sel; int32_t result; uint32_t count; uint64_t value; };
    AttrRec attrTable[48] {};
    uint32_t attrTableN {0};
    void record(uint32_t kind, uint32_t sel, IOReturn r, uint64_t value) {
        AttrRec *e = nullptr;
        for (uint32_t i = 0; i < attrTableN; i++) if (attrTable[i].kind == kind && attrTable[i].sel == sel) { e = &attrTable[i]; break; }
        if (!e) {   // the slot is reserved atomically: two threads that both saw 47 entries must not both take the 48th
            SInt32 slot = OSIncrementAtomic(reinterpret_cast<volatile SInt32 *>(&attrTableN));
            if (slot >= 48) { OSDecrementAtomic(reinterpret_cast<volatile SInt32 *>(&attrTableN)); return; }
            e = &attrTable[slot]; e->kind = kind; e->sel = sel;
        }
        e->result = static_cast<int32_t>(r); OSIncrementAtomic(reinterpret_cast<volatile SInt32 *>(&e->count)); e->value = value;
        uint32_t n = attrTableN > 48 ? 48 : attrTableN;
        OSData *d = OSData::withBytes(attrTable, sizeof(AttrRec) * n);
        if (d) { setProperty("attr-table", d); d->release(); }
    }

    // Experiments without a reboot: the property "attr-override" (OSData, 24-byte entries: kind, selector, result, unused, value as in attr-table) set from user space replaces the answer of
    // that (kind, selector); an empty OSData clears them. tools/rn_fbknob.c writes it.
    AttrRec overrides[16] {};
    uint32_t overrideN {0};
    const AttrRec *overrideFor(uint32_t kind, uint32_t sel) const {
        for (uint32_t i = 0; i < overrideN; i++) if (overrides[i].kind == kind && overrides[i].sel == sel) return &overrides[i];
        return nullptr;
    }
    IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE {
        OSDictionary *d = OSDynamicCast(OSDictionary, properties);
        OSData *o = d ? OSDynamicCast(OSData, d->getObject("attr-override")) : nullptr;
        if (!o) return IOFramebuffer::setProperties(properties);
        const uint32_t n = static_cast<uint32_t>(o->getLength() / sizeof(AttrRec));
        overrideN = n > 16 ? 16 : n;
        if (overrideN) memcpy(overrides, o->getBytesNoCopy(), overrideN * sizeof(AttrRec));
        setProperty("attr-override", o);
        return kIOReturnSuccess;
    }

    // IOFramebuffer.h: a subclass calls handleEvent when it changes power state, kIOFBNotifyWillPowerOff before it leaves the maximum state and kIOFBNotifyDidPowerOn after it enters it; that is
    // what tells the accelerator's display machine the framebuffer is on. Boot-arg rednavi_fb_notify=1.
    // What the base class does about power (boot-arg rednavi_fb_pmtrace=1): the IOService power virtuals are redefined only to note each call, with arguments, in the property pm-trace (the
    // newest 24), and then call IOFramebuffer. docs 2026-11-07: IOPowerManagement of this node has no MaxPowerState, so registerPowerDriver is suspected never to be called.
    static bool pmtraceOn() { static uint32_t v = 0, rd = 0; if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_pmtrace", &v, sizeof(v)); } return v != 0; }
    char pmLines[24][72] {};
    uint32_t pmCount {0};
    void pmNote(const char *fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!pmtraceOn()) return;
        va_list ap; va_start(ap, fmt);
        char *dst = pmLines[pmCount % 24];
        vsnprintf(dst, 72, fmt, ap);
        va_end(ap);
        pmCount++;
        OSArray *a = OSArray::withCapacity(24);
        if (!a) return;
        for (uint32_t i = pmCount > 24 ? pmCount - 24 : 0; i < pmCount; i++) { OSString *l = OSString::withCString(pmLines[i % 24]); if (l) { a->setObject(l); l->release(); } }
        setProperty("pm-trace", a);
        a->release();
    }
    void PMinit() APPLE_KEXT_OVERRIDE { pmNote("%u PMinit", pmCount); IOFramebuffer::PMinit(); }
    void PMstop() APPLE_KEXT_OVERRIDE { pmNote("%u PMstop", pmCount); IOFramebuffer::PMstop(); }
    void joinPMtree(IOService *driver) APPLE_KEXT_OVERRIDE { pmNote("%u joinPMtree(%p)", pmCount, (void *)driver); IOFramebuffer::joinPMtree(driver); }
    IOReturn registerPowerDriver(IOService *controllingDriver, IOPMPowerState *powerStates, unsigned long numberOfStates) APPLE_KEXT_OVERRIDE {
        IOReturn r = IOFramebuffer::registerPowerDriver(controllingDriver, powerStates, numberOfStates);
        pmNote("%u registerPowerDriver(%p, %lu states) -> 0x%x", pmCount, (void *)controllingDriver, numberOfStates, (unsigned)r);
        return r;
    }
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags f) APPLE_KEXT_OVERRIDE { unsigned long r = IOFramebuffer::initialPowerStateForDomainState(f); pmNote("%u initialPowerStateForDomainState(0x%lx) -> %lu", pmCount, (unsigned long)f, r); return r; }
    unsigned long powerStateForDomainState(IOPMPowerFlags f) APPLE_KEXT_OVERRIDE { unsigned long r = IOFramebuffer::powerStateForDomainState(f); pmNote("%u powerStateForDomainState(0x%lx) -> %lu", pmCount, (unsigned long)f, r); return r; }
    IOReturn powerStateWillChangeTo(IOPMPowerFlags c, unsigned long o, IOService *w) APPLE_KEXT_OVERRIDE {
        // NEVER call IOFramebuffer::powerStateWillChangeTo: base derefs its controller (null here, CR2 0x120) and panics.
        if (o == 0ul) {
            __atomic_store_n(&vblDisplayAwake, false, __ATOMIC_RELAXED);
            notifyHardwareVblPower(false);
            notifyDpmsPower(false);
        }
        pmNote("%u powerStateWillChangeTo(0x%lx, %lu) -> 0", pmCount, (unsigned long)c, o);
        return kIOPMAckImplied;
    }
    IOReturn powerStateDidChangeTo(IOPMPowerFlags c, unsigned long o, IOService *w) APPLE_KEXT_OVERRIDE {
        // NEVER call IOFramebuffer::powerStateDidChangeTo: base derefs its controller (null here, CR2 0x120) and panics.
        if (o > 0ul) {
            __atomic_store_n(&vblDisplayAwake, true, __ATOMIC_RELAXED);
            notifyDpmsPower(true);
            notifyHardwareVblPower(true);
            if (vblTimer) { __atomic_store_n(&vblDeadline, 0ull, __ATOMIC_RELAXED); scheduleVBlank(); }
        }
        pmNote("%u powerStateDidChangeTo(0x%lx, %lu) -> 0", pmCount, (unsigned long)c, o);
        return kIOPMAckImplied;
    }

    static uint32_t pmregMode() { static uint32_t v = 0, rd = 0; if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_pmreg", &v, sizeof(v)); } return v; }
    static bool pmregOn() { return pmregMode() != 0; }
    volatile int32_t pmPending {-1};      // -1 nothing, else the power state setPowerState was asked for, to be announced from the timer (handleEvent from the power thread hung the boot: mode 1)
    static bool deepColor10Bit() {
        static uint32_t v = 0, rd = 0;
        if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_10bit", &v, sizeof(v)); }
        return v == 1u;
    }

    bool vrrEnabled {false};

    void notifyDpmsPower(bool awake) {
        if (IOService *probe = getProvider()) {
            probe->callPlatformFunction("rednavi-dcn-dpms", false,
                                        awake ? reinterpret_cast<void *>(1) : nullptr,
                                        reinterpret_cast<void *>(static_cast<uintptr_t>(pipeIndex)),
                                        nullptr, nullptr);
        }
    }

    IOReturn setPowerState(unsigned long ordinal, IOService *device) APPLE_KEXT_OVERRIDE {
        if (!pmregOn()) { pmNote("%u setPowerState(%lu)", pmCount, ordinal); return IOFramebuffer::setPowerState(ordinal, device); }
        // IOFramebuffer.h: call handleEvent on power state changes (WillPowerOff before leaving the maximum state, DidPowerOn after entering it). Mode 1 does it here (the first try: the boot
        // stopped at the splash); mode 2 only notes the state and lets the timer do it.
        pmNote("%u setPowerState(%lu), mode %u", pmCount, ordinal, pmregMode());
        __atomic_store_n(&vblDisplayAwake, ordinal > 0, __ATOMIC_RELAXED);
        notifyHardwareVblPower(ordinal > 0);
        notifyDpmsPower(ordinal > 0);
        if (pmregMode() == 1) {
            if (ordinal > 0) handleEvent(kIOFBNotifyDidPowerOn);
            else handleEvent(kIOFBNotifyWillPowerOff);
        } else pmPending = static_cast<int32_t>(ordinal);
        OSNumber *on = OSNumber::withNumber(static_cast<uint64_t>(ordinal), 32);
        if (on) { setProperty("pm-set-state", on); on->release(); }
        return kIOPMAckImplied;
    }
    static bool notifyOn() { static uint32_t v = 0, rd = 0; if (!rd) { rd = 1; PE_parse_boot_argn("rednavi_fb_notify", &v, sizeof(v)); } return v != 0; }
    uint32_t notifySent {0};
    void notePower(const char *what, IOReturn r) {
        OSString *str = OSString::withCString(what);
        OSNumber *rn = OSNumber::withNumber(static_cast<uint64_t>(static_cast<uint32_t>(r)), 32);
        char key[24]; snprintf(key, sizeof(key), "notify-%u", notifySent++);
        if (str && notifySent < 8) setProperty(key, str);
        if (rn) setProperty("notify-last-result", rn);
        if (str) str->release();
        if (rn) rn->release();
    }

    IOReturn setAttribute(IOSelect attr, uintptr_t value) APPLE_KEXT_OVERRIDE {
        note(1, attr);
        if (attr == kIOPowerAttribute && value == 0) {
            __atomic_store_n(&vblDisplayAwake, false, __ATOMIC_RELAXED);
            attrState.setPower(false);
            notifyHardwareVblPower(false);
            notifyDpmsPower(false);
        }
        if (attr == kIOPowerAttribute && notifyOn() && value == 0 && !(fbExp() & 8)) notePower("WillPowerOff (powr 0)", handleEvent(kIOFBNotifyWillPowerOff));
        const AttrRec *ov = overrideFor(1, attr);
        IOReturn r;
        if (ov) r = static_cast<IOReturn>(ov->result);
        else if (attr == 'vrr ') {
            IOService *probe = getProvider();
            r = probe ? probe->callPlatformFunction("rednavi-set-vrr", true,
                                                    value ? reinterpret_cast<void *>(1) : nullptr,
                                                    reinterpret_cast<void *>(static_cast<uintptr_t>(pipeIndex)),
                                                    nullptr, nullptr)
                      : kIOReturnNotReady;
            if (r == kIOReturnSuccess) {
                vrrEnabled = (value != 0);
                setProperty("fb-vrr-enabled", vrrEnabled ? 1u : 0u, 32);
            }
        }
        else if ((fbExp() & 8) && attr == kIOWindowServerActiveAttribute)
            r = attrState.setWindowServerActive(value) ? kIOReturnSuccess : kIOReturnBadArgument;
        else if ((fbExp() & 8) && attr == kIOPowerAttribute) {                                             // power: the base first, then the event, and the base's "unsupported" is success
            if (value != 0) { r = IOFramebuffer::setAttribute(attr, value); notePower("DidPowerOn (powr, rednavi_fb_exp 8)", handleEvent(kIOFBNotifyDidPowerOn)); }
            else { notePower("WillPowerOff (powr 0, rednavi_fb_exp 8)", handleEvent(kIOFBNotifyWillPowerOff)); r = IOFramebuffer::setAttribute(attr, value); }
            if (r == kIOReturnUnsupported) r = kIOReturnSuccess;
        }
        else r = IOFramebuffer::setAttribute(attr, value);
        if (attr == kIOPowerAttribute && notifyOn() && value != 0 && !(fbExp() & 8)) notePower("DidPowerOn (powr)", handleEvent(kIOFBNotifyDidPowerOn));
        if (attr == kIOPowerAttribute && value != 0 && r == kIOReturnSuccess) {
            __atomic_store_n(&vblDisplayAwake, true, __ATOMIC_RELAXED);
            attrState.setPower(true);
            notifyDpmsPower(true);
            notifyHardwareVblPower(true);
            if (vblTimer && vblHwRegistered) { __atomic_store_n(&vblDeadline, 0ull, __ATOMIC_RELAXED); scheduleVBlank(); }
        }
        record(1, attr, r, value);
        return r;
    }
    // Hardware cursor: the probe publishes cursor-hw (and cursor-hw-256 for 256x256 HiDPI cursors).
    bool hwCursor() {
        static uint32_t on = 1, read;
        if (!read) { read = 1; uint32_t v; if (PE_parse_boot_argn("rednavi_hwcursor", &v, sizeof(v))) on = v != 0; }
        IOService *probe = getProvider();
        return on && probe && probe->getProperty("cursor-hw") == kOSBooleanTrue;
    }
    uint32_t *cursorBuf {nullptr};                                   // up to 256 x 256 ARGB, freed in free()
    size_t cursorBufBytes {0};
    IOReturn setCursorImage(void *cursorImage) APPLE_KEXT_OVERRIDE {
        note(6, 1);
        IOService *probe = getProvider();
        if (!hwCursor()) return kIOReturnUnsupported;
        const bool allow256 = probe && probe->getProperty("cursor-hw-256") == kOSBooleanTrue;
        const uint32_t maxDim = allow256 ? rn_navi33::cursor::kMaxDimension : 64u;
        const size_t needBytes = static_cast<size_t>(maxDim) * maxDim * 4u;
        if (!cursorBuf || cursorBufBytes < needBytes) {
            if (cursorBuf) { IOFree(cursorBuf, cursorBufBytes); cursorBuf = nullptr; cursorBufBytes = 0; }
            cursorBuf = static_cast<uint32_t *>(IOMalloc(needBytes));
            if (!cursorBuf) return kIOReturnNoMemory;
            cursorBufBytes = needBytes;
        }
        memset(cursorBuf, 0, needBytes);
        IOHardwareCursorDescriptor desc;
        memset(&desc, 0, sizeof(desc));
        desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
        desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
        desc.height = maxDim; desc.width = maxDim;
        desc.bitDepth = kIO32ARGBPixelFormat;
        IOHardwareCursorInfo info;
        memset(&info, 0, sizeof(info));
        info.majorVersion = kHardwareCursorInfoMajorVersion;
        info.minorVersion = kHardwareCursorInfoMinorVersion;
        info.hardwareCursorData = reinterpret_cast<UInt8 *>(cursorBuf);
        if (!convertCursorImage(cursorImage, &desc, &info) || info.cursorWidth == 0 || info.cursorHeight == 0 || info.cursorWidth > maxDim || info.cursorHeight > maxDim) {
            probe->callPlatformFunction("rednavi-cursor-state", true, nullptr, nullptr, nullptr, nullptr);          // hide the plane, the software cursor takes over
            return kIOReturnUnsupported;
        }
        const rn_navi33::cursor::Geometry geom = rn_navi33::cursor::selectGeometry(info.cursorWidth, info.cursorHeight);
        if (!geom.valid || geom.pitchPixels > maxDim) {
            probe->callPlatformFunction("rednavi-cursor-state", true, nullptr, nullptr, nullptr, nullptr);
            return kIOReturnUnsupported;
        }
        const uint32_t pitchPx = geom.pitchPixels;
        // The converter packs rows tightly at info.cursorWidth; spread them out to pitchPx (last row first).
        if (info.cursorWidth < pitchPx) {
            for (int y = static_cast<int>(info.cursorHeight) - 1; y >= 0; y--) {
                memmove(cursorBuf + static_cast<size_t>(y) * pitchPx,
                        cursorBuf + static_cast<size_t>(y) * info.cursorWidth,
                        static_cast<size_t>(info.cursorWidth) * 4u);
                memset(cursorBuf + static_cast<size_t>(y) * pitchPx + info.cursorWidth,
                       0, static_cast<size_t>(pitchPx - info.cursorWidth) * 4u);
            }
        }
        if (info.cursorHeight < pitchPx) {
            memset(cursorBuf + static_cast<size_t>(info.cursorHeight) * pitchPx,
                   0, static_cast<size_t>(pitchPx - info.cursorHeight) * pitchPx * 4u);
        }
        return probe->callPlatformFunction("rednavi-cursor-image", true, cursorBuf,
                                           reinterpret_cast<void *>(static_cast<uintptr_t>((info.cursorWidth << 16) | info.cursorHeight)),
                                           reinterpret_cast<void *>(static_cast<uintptr_t>(pitchPx)), nullptr);
    }

    struct GammaTableReq {
        uint32_t channelCount;
        uint32_t dataCount;
        uint32_t dataWidth;
        const void *data;
    };

    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
                           UInt32 dataWidth, void *data, bool /*syncToVBL*/) APPLE_KEXT_OVERRIDE {
        note(7, 'gama');
        if (!data || dataCount < 2u) return kIOReturnBadArgument;
        IOService *probe = getProvider();
        if (!probe) return kIOReturnNotReady;
        GammaTableReq req { channelCount, dataCount, dataWidth, data };
        const IOReturn r = probe->callPlatformFunction("rednavi-set-gamma", true, &req,
                                                       reinterpret_cast<void *>(static_cast<uintptr_t>(pipeIndex)),
                                                       nullptr, nullptr);
        if (r == kIOReturnSuccess) {
            gammaUpdates++;
            setProperty("fb-gamma-updates", gammaUpdates, 32);
        }
        return r;
    }

    IOReturn setGammaTable(UInt32 channelCount, UInt32 dataCount,
                           UInt32 dataWidth, void *data) APPLE_KEXT_OVERRIDE {
        return setGammaTable(channelCount, dataCount, dataWidth, data, true);
    }

    IOReturn setCLUTWithEntries(IOColorEntry *colors, UInt32 index,
                                UInt32 numEntries, IOOptionBits options) APPLE_KEXT_OVERRIDE {
        note(7, 'clut');
        if (!colors || numEntries == 0u || index + numEntries > 256u) return kIOReturnBadArgument;
        if (index == 0u && numEntries >= 2u) {
            const size_t bytes = static_cast<size_t>(numEntries) * 3u * sizeof(uint16_t);
            uint16_t *tbl = static_cast<uint16_t *>(IOMalloc(bytes));
            if (!tbl) return kIOReturnNoMemory;
            for (uint32_t i = 0; i < numEntries; i++) {
                tbl[i] = colors[i].red;
                tbl[numEntries + i] = colors[i].green;
                tbl[2u * numEntries + i] = colors[i].blue;
            }
            const IOReturn r = setGammaTable(3u, numEntries, 16u, tbl, (options & kSetCLUTImmediately) == 0u);
            IOFree(tbl, bytes);
            return r;
        }
        return kIOReturnSuccess;
    }
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) APPLE_KEXT_OVERRIDE {
        note(6, 2);
        if (!hwCursor()) return kIOReturnUnsupported;
        return getProvider()->callPlatformFunction("rednavi-cursor-state", true, reinterpret_cast<void *>(static_cast<intptr_t>(x)), reinterpret_cast<void *>(static_cast<intptr_t>(y)), visible ? reinterpret_cast<void *>(1) : nullptr, nullptr);
    }
    IOReturn getAttribute(IOSelect attr, uintptr_t *value) APPLE_KEXT_OVERRIDE {
        note(2, attr);
        const AttrRec *ov = overrideFor(2, attr);
        IOReturn r;
        if (!ov && attr == kIOHardwareCursorAttribute) { if (value) *value = hwCursor() ? 1 : 0; r = kIOReturnSuccess; }
        else if (!ov && attr == 'vrr ') { if (value) *value = vrrEnabled ? 1 : 0; r = kIOReturnSuccess; }
        else if (ov) { if (value) *value = static_cast<uintptr_t>(ov->value); r = static_cast<IOReturn>(ov->result); }
        else if ((fbExp() & 8) && attr == kIOWindowServerActiveAttribute) {
            if (value) *value = attrState.windowServerActiveValue();
            r = kIOReturnSuccess;
        }
        else r = IOFramebuffer::getAttribute(attr, value);
        record(2, attr, r, value ? *value : 0);
        return r;
    }
    IOReturn setAttributeForConnection(IOIndex c, IOSelect attr, uintptr_t value) APPLE_KEXT_OVERRIDE {
        note(3, attr);
        if (attr == kConnectionPower) notifyDpmsPower(value != 0);
        const AttrRec *ov3 = overrideFor(3, attr);
        IOReturn r = ov3 ? static_cast<IOReturn>(ov3->result) : (fbExp() & 8) && attr == kConnectionPower ? kIOReturnSuccess : IOFramebuffer::setAttributeForConnection(c, attr, value);
        record(3, attr, r, value);
        return r;
    }
    IOReturn getAttributeForConnection(IOIndex c, IOSelect attr, uintptr_t *value) APPLE_KEXT_OVERRIDE {
        note(4, attr);
        // IODisplay::readFramebufferEDID passes a null value pointer to ask only whether the attribute is supported.
        uintptr_t scratch = 0;
        if (!value) value = &scratch;
        IOReturn r;
        const AttrRec *ov4 = overrideFor(4, attr);
        if (ov4) { *value = static_cast<uintptr_t>(ov4->value); r = static_cast<IOReturn>(ov4->result); record(4, attr, r, *value); return r; }
        if (fbExp() & 8) {      // the answers of the reference driver; the base's for the rest
            switch (attr) {
            case kConnectionColorModesSupported:       *value = 1; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionColorDepthsSupported:      *value = deepColor10Bit() ? 6 : 2; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionControllerColorDepth:      *value = (curDepth == 1) ? 4 : 2; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionControllerDepthsSupported: *value = deepColor10Bit() ? 6 : 2; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionColorMode:                 *value = 1; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionCheckEnable:               *value = displayConnected ? 1 : 0; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionDisplayFlags:              *value = 0; record(4, attr, kIOReturnSuccess, *value); return kIOReturnSuccess;
            case kConnectionSupportsHLDDCSense:        r = hasDDCConnect(c) ? kIOReturnSuccess : kIOReturnUnsupported; *value = displayConnected ? 1 : 0; record(4, attr, r, *value); return r;
            case kConnectionSupportsLLDDCSense:
            case kConnectionSupportsAppleSense:
            case kConnectionDisplayParameterCount:
            case kConnectionDisplayParameters:         record(4, attr, kIOReturnUnsupported, 0); return kIOReturnUnsupported;
            default: break;
            }
        }
        switch (attr) {
        case kConnectionFlags:             *value = 0; r = kIOReturnSuccess; break;
        case kConnectionEnable:            *value = displayConnected ? 1 : 0; r = kIOReturnSuccess; break;
        case kConnectionSupportsHLDDCSense:
        case kConnectionSupportsLLDDCSense: *value = displayConnected ? 1 : 0; r = kIOReturnSuccess; break;
        case kConnectionSupportsAppleSense: r = kIOReturnUnsupported; break;
        default: r = IOFramebuffer::getAttributeForConnection(c, attr, value); break;
        }
        record(4, attr, r, *value);
        return r;
    }

    // The EDID the probe read through AUX/I2C is a property of the probe node ("edid", 128-byte blocks).
    bool hasDDCConnect(IOIndex) APPLE_KEXT_OVERRIDE {
        if (!displayConnected) return false;
        OSData *e = OSDynamicCast(OSData, getProvider() ? getProvider()->getProperty("edid") : nullptr);
        return e && e->getLength() >= 128;
    }

    IOReturn getDDCBlock(IOIndex, UInt32 block, IOSelect type, IOOptionBits, UInt8 *data, IOByteCount *length) APPLE_KEXT_OVERRIDE {
        OSData *e = OSDynamicCast(OSData, getProvider() ? getProvider()->getProperty("edid") : nullptr);
        if (!e || !data || !length || type != kIODDCBlockTypeEDID || block == 0 || e->getLength() < block * 128u) return kIOReturnUnsupported;
        if (*length > 128) *length = 128;
        memcpy(data, static_cast<const uint8_t *>(e->getBytesNoCopy()) + (block - 1) * 128, *length);
        return kIOReturnSuccess;
    }

    IOReturn enableController() APPLE_KEXT_OVERRIDE {
        calls[7]++;
        IOWorkLoop *wl = getWorkLoop();
        if (wl) {
            diagTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *t) {
                AMDRedNaviFB *self = static_cast<AMDRedNaviFB *>(o);
                if (!self->ghostGone && self->ghostTries < 300) {
                    self->ghostTries++;
                    if (self->removeBootFramebuffer(self->getProvider())) self->ghostGone = true;
                }
                if (IOService *probe = self->getProvider()) {
                    uint64_t hpdGen = 0;
                    if (readNumber(probe, "navi33-hpd-gen", &hpdGen) &&
                        static_cast<uint32_t>(hpdGen) != self->lastHpdGen) {
                        self->reloadFromProvider(probe);
                        self->deliverConnectInterrupt();
                    }
                }
                self->publishDiag();
                if (self->vblTimer) {
                    self->setProperty("rednavi-vbl-callbacks", __atomic_load_n(&self->vblTicks, __ATOMIC_RELAXED), 32);
                    self->setProperty("rednavi-vbl-hardware-samples", self->vblHardwareSamples, 32);
                    uint32_t regs = 0, en = 0;
                    IOLockLock(self->interruptLock);
                    regs = self->interrupts.count(kIOFBVBLInterruptType);
                    en = self->interrupts.enabledCount(kIOFBVBLInterruptType);
                    IOLockUnlock(self->interruptLock);
                    self->setProperty("rednavi-vbl-registrations", regs, 32);
                    self->setProperty("rednavi-vbl-enabled", en, 32);
                    self->setProperty("rednavi-vbl-deliveries", __atomic_load_n(&self->vblDeliveries, __ATOMIC_RELAXED), 32);
                    self->publishVblIrqTelemetry();
                }
                // Power: a framebuffer at power state 0 never tells the accelerator's display machine it is on ("isFramebufferActive" false: the display pipe is inactive and
                // WindowServer's request for it, client type 4, is refused). A real framebuffer sits at its top state (2). The state is published and, while it is not 2, raised
                // (rednavi_fb_pm=0 leaves it alone).
                if (self->pmPending >= 0) {
                    const int32_t st = self->pmPending;
                    self->pmPending = -1;
                    self->notePower(st > 0 ? "DidPowerOn (setPowerState, timer)" : "WillPowerOff (setPowerState, timer)", self->handleEvent(st > 0 ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff));
                }
                if (notifyOn()) {
                    static uint32_t ticks = 0;
                    ticks++;
                    if (ticks == 45 || ticks == 130) {     // after the accelerator's display machine has started (about 20 s after boot); the second one after its registration (90 s later)
                        self->notePower("WillPowerOn (timer)", self->handleEvent(kIOFBNotifyWillPowerOn));
                        self->notePower("DidPowerOn (timer)", self->handleEvent(kIOFBNotifyDidPowerOn));
                    }
                }
                const uint32_t pm = static_cast<uint32_t>(self->getPowerState());
                OSNumber *pn = OSNumber::withNumber(pm, 32);
                if (pn) { self->setProperty("pm-state", pn); pn->release(); }
                static uint32_t pmArg = 1, pmRead;
                if (!pmRead) { pmRead = 1; PE_parse_boot_argn("rednavi_fb_pm", &pmArg, sizeof(pmArg)); }
                if (pmArg && pm < 2 && self->pmTries < 30) {
                    self->pmTries++;
                    IOReturn pr = self->changePowerStateTo(2);
                    OSNumber *rn = OSNumber::withNumber(static_cast<uint64_t>(static_cast<uint32_t>(pr)), 32);
                    if (rn) { self->setProperty("pm-raise-result", rn); rn->release(); }
                }
                t->setTimeoutMS(1000);
            });
            if (fbExp() & 16) {
                vblTimer = IOTimerEventSource::timerEventSource(this, [](OSObject *o, IOTimerEventSource *t) {
                    AMDRedNaviFB *self = static_cast<AMDRedNaviFB *>(o);
                    if (!self->vblStateLock) return;
                    uint64_t nowAbs = 0;
                    IOLockLock(self->vblStateLock);
                    const uint64_t nowNs = uptimeNs(&nowAbs);
                    const uint64_t nominalNs = self->nominalVBlankPeriodNs();
                    const auto dec = self->vblWatchdog.onTimerTick(nowNs, nominalNs);
                    if (dec.action != rn_navi33::dcn_vbl_irq::TimerAction::DeferWatchdog) {
                        // A phase correction moves the next deadline. It cannot
                        // move this tick into the future or rewrite a prior IRQ.
                        uint64_t periodAbs = 0;
                        nanoseconds_to_absolutetime(nominalNs, &periodAbs);
                        const uint64_t fired = __atomic_load_n(&self->vblDeadline, __ATOMIC_RELAXED);
                        self->vblTimeSlot.storeTimer(nowAbs, fired, periodAbs);
                    }
                    IOLockUnlock(self->vblStateLock);
                    if (dec.action == rn_navi33::dcn_vbl_irq::TimerAction::DeferWatchdog) {
                        uint64_t nextAbs = 0;
                        nanoseconds_to_absolutetime(dec.nextWatchdogNs, &nextAbs);
                        if (nextAbs <= nowAbs) {
                            uint64_t stepAbs = 0;
                            nanoseconds_to_absolutetime(rn_navi33::dcn_vbl_irq::watchdogTimeoutNs(nominalNs), &stepAbs);
                            nextAbs = nowAbs + stepAbs;
                        }
                        // If this wake delivers a fallback tick, the next
                        // phase sample must use the already-fired edge guard.
                        __atomic_store_n(&self->vblDeadline, nextAbs, __ATOMIC_RELAXED);
                        t->wakeAtTime(nextAbs);
                        return;
                    }
                    self->scheduleVBlank();
                    self->deliverVBlankCallbacks();
                });
                if (vblTimer && wl->addEventSource(vblTimer) == kIOReturnSuccess) {
                    registerHardwareVBlank(getProvider());
                    scheduleVBlank();
                }
            }
            if (diagTimer && wl->addEventSource(diagTimer) == kIOReturnSuccess) diagTimer->setTimeoutMS(1000);
        }
        publishDiag();
        IOLog("RedNaviFB: enabled, %ux%u at physical 0x%llx\n", fbWidth, fbHeight, scanoutPhys);
        return kIOReturnSuccess;
    }

    // Interrupts (bit 4): the vertical blank and the connection-changed types are accepted, the rest are unsupported. More than one client registers for the vertical blank type: the family itself
    // (IOFramebuffer::open installs IOFramebuffer::handleVBL) and the accelerator's display pipe (IOAccelDisplayPipe installs signalVBLInterrupt). With the single slot this driver used to keep the
    // second registration replaced the first, IOFramebuffer::handleVBL was never called and the shared memory of the framebuffer kept vblCount 0 / vblDelta 0 - measured 2026-11-21 on the RX 7600,
    // where the window server then paced the display at 30 Hz. The table keeps every registration under interruptLock and the timer delivers to all of them; a new registration of the same
    // procedure takes the place of the older one, as the single slot did for the display pipe, because whether a pipe unregisters before it is freed is not known. The procedures are called whatever
    // their enabled state: that is the behaviour that has run on hardware so far (the old setInterruptState ignored the state, and IOAccelDisplayPipe disables its registration right after making
    // it); honouring the state is a later experiment. This fix is not yet verified on hardware.
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **interruptRef) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) return IOFramebuffer::registerForInterruptType(type, proc, target, ref, interruptRef);
        IOLog("RedNaviFB: registerForInterruptType('%c%c%c%c')\n", (char)(type >> 24), (char)(type >> 16), (char)(type >> 8), (char)type);
        if (type != kIOFBVBLInterruptType && type != kIOFBConnectInterruptType) return kIOReturnUnsupported;
        IOLockLock(interruptLock);
        void *handle = interrupts.add(type, proc, target, ref);
        if (handle) vblRegistered = interrupts.count(kIOFBVBLInterruptType);
        IOLockUnlock(interruptLock);
        if (!handle) return kIOReturnNoResources;
        if (interruptRef) *interruptRef = handle;
        return kIOReturnSuccess;
    }
    // Report the exact hardware VBlank IRQ timestamp and period when DCN VBL IRQ
    // is active, or the phase-locked timer tick/period during fallback/timer-only
    // operation. Lock-free seqlock keeps time/delta tear-free across mode changes.
    void getVBLTime(AbsoluteTime *time, AbsoluteTime *delta) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) { IOFramebuffer::getVBLTime(time, delta); return; }
        uint64_t last = 0, period = 0;
        if (!vblTimeSlot.load(&last, &period)) { IOFramebuffer::getVBLTime(time, delta); return; }
        if (time) AbsoluteTime_to_scalar(time) = last;
        if (delta) AbsoluteTime_to_scalar(delta) = period;
    }
    IOReturn unregisterInterrupt(void *interruptRef) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) return IOFramebuffer::unregisterInterrupt(interruptRef);
        IOLockLock(interruptLock);
        const bool removed = interrupts.remove(interruptRef);
        vblRegistered = interrupts.count(kIOFBVBLInterruptType);
        IOLockUnlock(interruptLock);
        return removed ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    IOReturn setInterruptState(void *interruptRef, UInt32 state) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 16)) return IOFramebuffer::setInterruptState(interruptRef, state);
        IOLockLock(interruptLock);
        const bool known = interrupts.setEnabled(interruptRef, state != kDisabledInterruptState);
        IOLockUnlock(interruptLock);
        return known ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    IOReturn setApertureEnable(IOPixelAperture aperture, IOOptionBits enable) APPLE_KEXT_OVERRIDE {
        if (!(fbExp() & 32)) return IOFramebuffer::setApertureEnable(aperture, enable);
        return kIOReturnSuccess;
    }

    IODeviceMemory *getApertureRange(IOPixelAperture aperture) APPLE_KEXT_OVERRIDE {
        calls[0]++;
        publishDiag();
        if (aperture != kIOFBSystemAperture) return nullptr;
        IODeviceMemory *m = IODeviceMemory::withRange(scanoutPhys, static_cast<IOPhysicalLength>(fbPitch) * fbHeight);
        if (m) m->setTag(kIOMapWriteCombineCache);    // VRAM through the BAR: write-combined, never plain cached
        return m;
    }

    IODeviceMemory *getVRAMRange() APPLE_KEXT_OVERRIDE {
        if (fbExp() & 32) {      // the reference returns the whole BAR that holds the scanout, not the sub-range of it (the 256 MB the machine maps; the scanout sits at the start of the visible VRAM)
            IODeviceMemory *m = IODeviceMemory::withRange(scanoutPhys & ~0x0fffffffULL, 0x10000000);
            if (m) m->setTag(kIOMapWriteCombineCache);
            return m;
        }
        return getApertureRange(kIOFBSystemAperture);
    }

    const char *getPixelFormats() APPLE_KEXT_OVERRIDE {
        return deepColor10Bit() ? (IO32BitDirectPixels "\0" kIO30BitDirectPixels "\0") : IO32BitDirectPixels "\0";
    }

    IOItemCount getDisplayModeCount() APPLE_KEXT_OVERRIDE {
        noteMode(1, modeCount, 0, 0, 0, 0, 0, 0);
        return modeCount;
    }

    IOReturn getDisplayModes(IODisplayModeID *ids) APPLE_KEXT_OVERRIDE {
        if (!ids) return kIOReturnBadArgument;
        for (uint32_t i = 0; i < modeCount; i++) ids[i] = static_cast<IODisplayModeID>(i + 1);
        noteMode(2, modeCount, modeCount ? ids[0] : 0, 0, 0, 0, 0, kIOReturnSuccess);
        return kIOReturnSuccess;
    }

    // Zero names the live mode for read-only queries. Only the one-based IDs
    // returned by getDisplayModes may be passed to setDisplayMode.
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) APPLE_KEXT_OVERRIDE {
        if (!info) return kIOReturnBadArgument;
        const uint32_t index = mode ? static_cast<uint32_t>(mode) - 1 : curMode;
        if (index >= modeCount) {
            noteMode(3, mode, modeCount, 0, 0, 0, 0, kIOReturnUnsupportedMode);
            return kIOReturnUnsupportedMode;
        }
        const RNFbMode &m = modes[index];
        const bool hiDpi = modeHiDpi[index];
        bzero(info, sizeof(*info));
        info->nominalWidth = hiDpi ? (m.w / 2u) : m.w;
        info->nominalHeight = hiDpi ? (m.h / 2u) : m.h;
        info->refreshRate = m.refresh << 16;
        if (singleTiming.pclk_khz && index == curMode) {
            info->refreshRate = rn_navi33::fb::refreshFixed1616(singleTiming);
        } else if (IOService *probe = getProvider()) {
            OSObject *property = probe->copyProperty("fb-mode-timings");
            if (OSData *mt = OSDynamicCast(OSData, property)) {
                const size_t nTimings = mt->getLength() / sizeof(rn_mode);
                if (m.probeIndex < nTimings) {
                    rn_mode rm;
                    memcpy(&rm, static_cast<const uint8_t *>(mt->getBytesNoCopy()) +
                                static_cast<size_t>(m.probeIndex) * sizeof(rn_mode), sizeof(rm));
                    if (rm.hactive == m.w && rm.vactive == m.h)
                        info->refreshRate = rn_navi33::fb::refreshFixed1616(rm);
                }
            }
            if (property) property->release();
        }
        info->maxDepthIndex = deepColor10Bit() ? 1 : 0;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                      (index == defaultMode ? kDisplayModeDefaultFlag : 0) |
                      (hiDpi ? kDisplayModeValidForHiResFlag : 0);
        // Experiment (boot-arg rednavi_fb_accbacked=1): a mode the accelerator scans out carries kDisplayModeAcceleratorBackedFlag (IOGraphicsTypes.h); the accelerator's display machine
        // says "framebuffer active" (and its pipe accepts transactions) only for such a mode, if the guess of 2026-11-07 holds. Neither Intel's registry entry nor ours had it.
        static uint32_t accBacked = 0, accRead = 0;
        if (!accRead) { accRead = 1; PE_parse_boot_argn("rednavi_fb_accbacked", &accBacked, sizeof(accBacked)); }
        if (accBacked) info->flags |= kDisplayModeAcceleratorBackedFlag;
        noteMode(3, mode, info->nominalWidth, info->nominalHeight, info->refreshRate, info->flags, info->maxDepthIndex, kIOReturnSuccess);
        return kIOReturnSuccess;
    }

    // Native mode timings are available even when there is only one mode. Older
    // probes can still supply just the on-wire timing through "fb-timing".
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) APPLE_KEXT_OVERRIDE {
        if (!hasModeTimings && modeCount <= 1 && !(fbExp() & 1))
            return IOFramebuffer::getTimingInfoForDisplayMode(mode, info);
        const uint32_t index = mode ? static_cast<uint32_t>(mode) - 1 : curMode;
        if (!info || mode > modeCount || index >= modeCount) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        info->flags = 0;
        IOService *probe = getProvider();
        rn_navi33::fb::DetailedTiming dt;
        bool have = singleTiming.pclk_khz && index == curMode &&
            rn_navi33::fb::detailedTimingFromMode(singleTiming, modes[index].w, modes[index].h, &dt);
        if (!have && probe) {
            OSObject *property = probe->copyProperty("fb-mode-timings");
            if (OSData *mt = OSDynamicCast(OSData, property))
                have = rn_navi33::fb::detailedTimingAt(mt->getBytesNoCopy(), mt->getLength(),
                                                      modes[index].probeIndex, modes[index].w, modes[index].h, &dt);
            if (property) property->release();
        }
        if (!have && index == curMode && probe) {
            OSObject *property = probe->copyProperty("fb-timing");
            OSData *t = OSDynamicCast(OSData, property);
            if (t && rn_navi33::fb::detailedTiming(t->getBytesNoCopy(), t->getLength(), modes[index].w, modes[index].h, &dt))
                have = true;
            if (property) property->release();
        }
        if (have) {
            info->flags = kIODetailedTimingValid;
            IODetailedTimingInformationV2 &v = info->detailedInfo.v2;
            v.pixelClock = v.minPixelClock = v.maxPixelClock = dt.pixelClockHz;
            v.horizontalActive = dt.hActive;
            v.horizontalBlanking = dt.hBlanking;
            v.horizontalSyncOffset = dt.hSyncOffset;
            v.horizontalSyncPulseWidth = dt.hSyncWidth;
            v.verticalActive = dt.vActive;
            v.verticalBlanking = dt.vBlanking;
            v.verticalSyncOffset = dt.vSyncOffset;
            v.verticalSyncPulseWidth = dt.vSyncWidth;
            v.horizontalSyncConfig = dt.hSyncPositive ? kIOSyncPositivePolarity : 0;
            v.verticalSyncConfig = dt.vSyncPositive ? kIOSyncPositivePolarity : 0;
            v.numLinks = 1;
            v.pixelEncoding = kIOPixelEncodingRGB444;
            v.bitsPerColorComponent = (curDepth == 1 && deepColor10Bit()) ? kIOBitsPerColorComponent10 : kIOBitsPerColorComponent8;
            v.colorimetry = kIOColorimetryNativeRGB;
            v.dynamicRange = 1;
        }
        return kIOReturnSuccess;
    }
    IOReturn connectFlags(IOIndex index, IODisplayModeID mode, IOOptionBits *flags) APPLE_KEXT_OVERRIDE {
        if (!hasModeTimings && modeCount <= 1 && !(fbExp() & 2))
            return IOFramebuffer::connectFlags(index, mode, flags);
        if (index != 0) return kIOReturnBadArgument;
        const uint32_t idx = mode ? static_cast<uint32_t>(mode) - 1 : curMode;
        if (mode > modeCount || idx >= modeCount) return kIOReturnUnsupportedMode;
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                            (idx == defaultMode ? kDisplayModeDefaultFlag : 0);
        return kIOReturnSuccess;
    }

    // Keep the existing P4 depth masks. The SDK marks this method obsolete.
    // A CoreDisplay lookup warning alone does not identify the failed callback.
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID mode, IOIndex depth) APPLE_KEXT_OVERRIDE {
        UInt64 formats = 0ULL;
        if (depth == 0) formats = 1ULL;
        else if (depth == 1 && deepColor10Bit()) formats = 2ULL;
        noteMode(4, mode, depth, static_cast<uint32_t>(formats), 0, 0, 0, 0);
        return formats;
    }

    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                 IOPixelInformation *pi) APPLE_KEXT_OVERRIDE {
        if (!pi) return kIOReturnBadArgument;
        const uint32_t index = mode ? static_cast<uint32_t>(mode) - 1 : curMode;
        const bool depthOk = (depth == 0) || (depth == 1 && deepColor10Bit());
        if (index >= modeCount || !depthOk || aperture != kIOFBSystemAperture) {
            noteMode(5, mode, depth, aperture, 0, 0, 0, kIOReturnUnsupportedMode);
            return kIOReturnUnsupportedMode;
        }
        const RNFbMode &m = modes[index];
        bzero(pi, sizeof(*pi));
        if (depth == 1) {
            strlcpy(pi->pixelFormat, kIO30BitDirectPixels, sizeof(pi->pixelFormat));
            pi->bitsPerComponent = 10;
            pi->componentMasks[0] = 0x3ff00000;
            pi->componentMasks[1] = 0x000ffc00;
            pi->componentMasks[2] = 0x000003ff;
        } else {
            strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
            pi->bitsPerComponent = 8;
            pi->componentMasks[0] = 0x00ff0000;
            pi->componentMasks[1] = 0x0000ff00;
            pi->componentMasks[2] = 0x000000ff;
        }
        pi->flags = 0;
        pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = 3;
        pi->bitsPerPixel = 32;
        pi->bytesPerRow = rn_navi33::fb::queryPitch(m, index == curMode, fbWidth, fbHeight, fbPitch, pitchBytes(m.w));
        pi->activeWidth = m.w;
        pi->activeHeight = m.h;
        noteMode(5, mode, depth, aperture, pi->bitsPerPixel, pi->bytesPerRow, pi->flags, kIOReturnSuccess);
        return kIOReturnSuccess;
    }

    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE {
        if (mode) *mode = static_cast<IODisplayModeID>(curMode + 1);
        if (depth) *depth = curDepth;
        noteMode(6, mode ? *mode : 0, depth ? *depth : 0, modeCount, 0, 0, 0, kIOReturnSuccess);
        return kIOReturnSuccess;
    }

    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) APPLE_KEXT_OVERRIDE {
        IOReturn r = getCurrentDisplayMode(mode, depth);
        noteMode(7, mode ? *mode : 0, depth ? *depth : 0, modeCount, 0, 0, 0, r);
        return r;
    }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }

    // A mode change: ask the probe to reprogram the pipe (quiesce, DISPCLK, link training if needed, mode registers),
    // then follow its geometry. WindowServer reads the aperture and pixel information again afterwards.
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) APPLE_KEXT_OVERRIDE {
        calls[5]++;
        const bool depthOk = (depth == 0) || (depth == 1 && deepColor10Bit());
        if (mode < 1 || static_cast<uint32_t>(mode) > modeCount || !depthOk) {
            noteMode(8, mode, depth, curMode, modeCount, 0, 0, kIOReturnUnsupportedMode);
            return kIOReturnUnsupportedMode;
        }
        IOService *probe = getProvider();
        if (!probe) return kIOReturnNotReady;
        const uint32_t targetIdx = static_cast<uint32_t>(mode - 1);
        const RNFbMode &m = modes[targetIdx];
        const bool needWireChange = (modes[curMode].probeIndex != m.probeIndex);
        if (!needWireChange && depth == curDepth) {
            curMode = targetIdx;
            noteMode(8, mode, depth, curMode, modeCount, 1, 0, kIOReturnSuccess);
            return kIOReturnSuccess;
        }
        const uint32_t prevProbeIdx = modes[curMode].probeIndex;
        if (needWireChange) {
            IOLog("RedNaviFB: mode change to %ux%u@%u (depth %d%s)\n",
                  m.w, m.h, m.refresh, static_cast<int>(depth), modeHiDpi[targetIdx] ? ", HiDPI" : "");
            IOReturn r = probe->callPlatformFunction("rednavi-set-mode", true, reinterpret_cast<void *>(static_cast<uintptr_t>(m.probeIndex)), nullptr, nullptr, nullptr);
            if (r != kIOReturnSuccess) {
                IOLog("RedNaviFB: the probe refused the mode change (0x%x)\n", r);
                return r;
            }
        }
        if (depth != curDepth) {
            IOReturn dr = probe->callPlatformFunction("rednavi-set-depth", true,
                                                      reinterpret_cast<void *>(static_cast<uintptr_t>(depth)),
                                                      reinterpret_cast<void *>(static_cast<uintptr_t>(pipeIndex)),
                                                      nullptr, nullptr);
            if (dr != kIOReturnSuccess) {
                IOLog("RedNaviFB: the probe refused depth %d (0x%x)\n", static_cast<int>(depth), dr);
                if (needWireChange) {
                    IOReturn rb = probe->callPlatformFunction("rednavi-set-mode", true, reinterpret_cast<void *>(static_cast<uintptr_t>(prevProbeIdx)), nullptr, nullptr, nullptr);
                    if (rb != kIOReturnSuccess) {
                        // Rollback failed: sync cached framebuffer geometry to the live new wire mode.
                        curMode = targetIdx;
                        fbWidth = m.w; fbHeight = m.h;
                        uint64_t v;
                        if (readNumber(probe, "fb-scanout-phys", &v)) scanoutPhys = v;
                        fbPitch = readNumber(probe, "fb-pitch", &v) ? static_cast<uint32_t>(v) : pitchBytes(m.w);
                        fbRefresh = readNumber(probe, "fb-refresh", &v) ? static_cast<uint32_t>(v) : m.refresh;
                        if (diagMap) { diagMap->release(); diagMap = nullptr; }
                        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(scanoutPhys, fbPitch * fbHeight, kIODirectionInOut);
                        if (md) { diagMap = md->map(kIOMapInhibitCache); md->release(); }
                    }
                    syncHardwareVBlankAfterModeChange(probe);
                }
                return dr;
            }
            curDepth = depth;
        }
        curMode = targetIdx;
        fbWidth = m.w; fbHeight = m.h;
        // The probe republishes the geometry for the new mode (a resolution change moves the surface);
        // take its answers, with the mode list's own numbers as the fallback.
        uint64_t v;
        if (readNumber(probe, "fb-scanout-phys", &v)) scanoutPhys = v;
        fbPitch = readNumber(probe, "fb-pitch", &v) ? static_cast<uint32_t>(v) : pitchBytes(m.w);
        fbRefresh = readNumber(probe, "fb-refresh", &v) ? static_cast<uint32_t>(v) : m.refresh;
        if (diagMap) { diagMap->release(); diagMap = nullptr; }
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(scanoutPhys, fbPitch * fbHeight, kIODirectionInOut);
        if (md) { diagMap = md->map(kIOMapInhibitCache); md->release(); }
        syncHardwareVBlankAfterModeChange(probe);
        noteMode(8, mode, depth, curMode, modeCount, 2, 0, kIOReturnSuccess);
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(AMDRedNaviFB, IOFramebuffer)
