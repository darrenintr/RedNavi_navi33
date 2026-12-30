# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Host source audit for Navi 33 DCN 3.2.1 OTG0 hardware VBlank IRQ wiring:
verifies opt-in gating, zero driver dependencies in pure policy header,
CP EOP priority over VBL callbacks, modeset disarm/rearm, UAF-safe teardown,
lock-free getVBLTime(), and IORegistry jitter telemetry."""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "RedNavi/navi33_dcn_vbl_irq.h"
PROBE = ROOT / "RedNavi/kern_probe.cpp"
FB = ROOT / "RedNaviFB/kern_fb.cpp"


class DcnVblIrqGateSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.header = HEADER.read_text(encoding="utf-8")
        cls.probe = PROBE.read_text(encoding="utf-8")
        cls.fb = FB.read_text(encoding="utf-8")

    def slice_between(self, text, start, end):
        head = text.index(start)
        return text[head:text.index(end, head)]

    def test_policy_header_has_no_driver_dependencies(self):
        code_only = re.sub(r"//.*", "", self.header)
        code_only = re.sub(r"/\*.*?\*/", "", code_only, flags=re.S)
        for forbidden in ("IOKit", "IOService", "IOLock", "kern_probe", "gfx11.h"):
            self.assertNotIn(forbidden, code_only, msg=forbidden)
        includes = re.findall(r"^\s*#include\s+(.+?)\s*$", code_only, flags=re.M)
        self.assertEqual(includes, ["<stdint.h>", '"navi33_irq_owner.h"'])

    def test_opt_in_boot_arg_is_checked_before_hardware_writes(self):
        self.assertIn('#include "navi33_dcn_vbl_irq.h"', self.probe)
        boot_fn = self.slice_between(
            self.probe,
            "rn_navi33::dcn_vbl_irq::Mode RedNaviProbe::dcnVblBootMode()",
            "bool RedNaviProbe::dcnVblRegOffsets(",
        )
        self.assertIn('"rednavi_dcn_vbl_irq"', boot_fn)
        self.assertIn("rn_navi33::dcn_vbl_irq::parseBootArg", boot_fn)

        sync_fn = self.slice_between(
            self.probe,
            "bool RedNaviProbe::syncDcnVblIrqHardware(",
            "void RedNaviProbe::deliverDcnVbl(",
        )
        # Disabled mode must return before taking locks or writing registers.
        self.assertIn("if (g.optInMode == Mode::Disabled || !navi33IrqLock)", sync_fn)
        self.assertLess(
            sync_fn.index("if (g.optInMode == Mode::Disabled || !navi33IrqLock)"),
            sync_fn.index("wr(syncOff,"),
        )
        # Linux enable sequence: ACK stale pending event before setting enable bit.
        self.assertLess(
            sync_fn.index("buildAckValue("),
            sync_fn.index("buildEnableValue("),
        )

    def test_cp_eop_wakeups_precede_vbl_callback_delivery(self):
        handler = self.slice_between(
            self.probe,
            "void RedNaviProbe::navi33IrqHandler(",
            "uint32_t RedNaviProbe::navi33IrqDrainRing(",
        )
        self.assertIn("notifyFenceClients", handler)
        self.assertIn("deliverDcnVbl", handler)
        self.assertLess(
            handler.index("notifyFenceClients"),
            handler.index("deliverDcnVbl"),
        )

    def test_modeset_disarms_before_programming_and_rearms_after(self):
        modeset = self.slice_between(
            self.probe,
            "IOReturn RedNaviProbe::navi33SetModeLive(",
            "void RedNaviProbe::navi33LoadVbiosConnectors()",
        )
        self.assertLess(
            modeset.index("dcnVblModesetActive, true"),
            modeset.index("navi33ProgramMode(m,"),
        )
        self.assertLess(
            modeset.index("syncDcnVblIrqHardware(false)"),
            modeset.index("navi33ProgramMode(m,"),
        )
        self.assertLess(
            modeset.index("navi33ProgramMode(m,"),
            modeset.index("syncDcnVblIrqHardware(true)"),
        )

    def test_probe_stop_disarms_dcn_vbl_before_removing_irq_source(self):
        stop = self.slice_between(
            self.probe,
            "void RedNaviProbe::stop(IOService *provider)",
            "IOService::stop(provider);",
        )
        self.assertIn("disarmDcnVblIrqLocked();", stop)
        self.assertLess(
            stop.index("disarmDcnVblIrqLocked();"),
            stop.index("navi33IrqSrc->disable();"),
        )
        self.assertLess(
            stop.index("navi33IrqWorkLoop->removeEventSource(navi33IrqSrc);"),
            stop.index("IOLockFree(dcnVblCbLock);"),
        )

    def test_fb_stop_unregisters_before_cancelling_timers_and_stopping(self):
        stop = self.slice_between(
            self.fb,
            "void stop(IOService *provider) APPLE_KEXT_OVERRIDE",
            "void free() APPLE_KEXT_OVERRIDE",
        )
        self.assertIn('"rednavi-dcn-vbl-unregister"', stop)
        self.assertLess(
            stop.index('"rednavi-dcn-vbl-unregister"'),
            stop.index("vblTimer->cancelTimeout()"),
        )
        self.assertLess(
            stop.index('"rednavi-dcn-vbl-unregister"'),
            stop.index("IOFramebuffer::stop(provider);"),
        )

    def test_fb_get_vbl_time_uses_lock_free_seqlock(self):
        get_vbl = self.slice_between(
            self.fb,
            "void getVBLTime(AbsoluteTime *time, AbsoluteTime *delta)",
            "IOReturn unregisterInterrupt(",
        )
        self.assertIn("vblTimeSlot.load(", get_vbl)
        self.assertNotIn("IOLockLock", get_vbl)

    def test_timer_publishes_a_fired_tick_and_retains_watchdog_deadline(self):
        schedule = self.slice_between(self.fb, "void scheduleVBlank()", "IOMemoryMap *diagMap")
        self.assertIn("nominalVBlankPeriodNs()", schedule)
        self.assertNotIn("vblTimeSlot.store", schedule)
        timer = self.slice_between(self.fb, "vblTimer = IOTimerEventSource::timerEventSource(",
                                   "if (vblTimer && wl->addEventSource")
        publish = timer.index("vblTimeSlot.storeTimer(")
        self.assertLess(timer.index("onTimerTick("), publish)
        self.assertLess(publish, timer.index("IOLockUnlock(self->vblStateLock)"))
        self.assertLess(timer.index("&self->vblDeadline, nextAbs"), timer.index("t->wakeAtTime(nextAbs)"))
        self.assertLess(timer.index("self->scheduleVBlank()"), timer.index("self->deliverVBlankCallbacks()"))

    def test_fb_publishes_vbl_irq_and_jitter_telemetry(self):
        pub = self.slice_between(
            self.fb,
            "void publishVblIrqTelemetry()",
            "void scheduleVBlank()",
        )
        for key in (
            '"hw_vbl_irqs"',
            '"hw_vbl_deliveries"',
            '"timer_fallbacks"',
            '"last_vbl_ns"',
            '"min_interval_ns"',
            '"max_interval_ns"',
            '"jitter_lt_100us"',
            '"jitter_ge_2ms"',
            '"fb-vbl-irq"',
        ):
            self.assertIn(key, pub)


if __name__ == "__main__":
    unittest.main()
