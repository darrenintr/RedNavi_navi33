"""Host source audit of the queue-hang policy: the Navi 32 SDMA queue reset
must not run on Navi 33, whose compute queue belongs to the MES."""
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "RedNavi/kern_probe.cpp"
POLICY = ROOT / "RedNavi/rn_queue_hang_policy.h"


class QueueHangGateSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = KERN.read_text(encoding="utf-8")

    def case(self, start, end):
        head = self.source.index(start)
        return self.source[head:self.source.index(end, head)]

    def test_policy_header_is_included(self):
        self.assertIn('#include "rn_queue_hang_policy.h"', self.source)

    def test_wait_seq_consults_the_policy(self):
        block = self.case("case RN_UC_WAIT_SEQ:", "case RN_UC_PRESENT:")
        self.assertIn("rn_queue_hang::inspect", block)
        self.assertIn("rn_queue_hang::lostRange", block)

    def test_wait_seq_resets_only_where_the_policy_allows_it(self):
        block = self.case("case RN_UC_WAIT_SEQ:", "case RN_UC_PRESENT:")
        hang = block[block.index("if (!hangChecked && elapsedMs >= gpuOwner->hangMs"):]
        # The reset is behind the decision that says a reset exists on this
        # card, and nowhere else.
        self.assertLess(hang.index("mayResetHardware"), hang.index("resetGfxQueue("))
        self.assertLess(hang.index("mayResetHardware"), hang.index("resetQueue("))
        tail = hang[hang.index("mustReportLost"):]
        self.assertNotIn("resetQueue(", tail)
        self.assertNotIn("resetGfxQueue(", tail)

    def test_client_close_drains_active_waits(self):
        block = self.case("IOReturn clientClose()", "IOReturn clientMemoryForType(")
        self.assertIn("closing = true;", block)
        self.assertIn("IOLockWakeup(lock, &waitEvent, false);", block)
        self.assertIn("while (activeWaits > 0) IOLockSleep(lock, &activeWaits, THREAD_UNINT);", block)
        self.assertIn("gpuIdleLocked()", block)
        self.assertLess(block.index("while (activeWaits > 0)"), block.index("gpuIdleLocked()"))
        self.assertLess(block.index("gpuIdleLocked()"), block.index("freeAll(gpuIdle);"))

    def test_wait_seq_reports_the_work_as_lost_on_navi33(self):
        block = self.case("case RN_UC_WAIT_SEQ:", "case RN_UC_PRESENT:")
        tail = block[block.index("mustReportLost"):]
        self.assertIn("lostRange(", tail)
        self.assertIn("lostFrom", tail)
        self.assertIn("gfxLostFrom", tail)

    def test_explicit_queue_reset_uses_the_mes_reset_on_navi33(self):
        block = self.case("case RN_UC_QUEUE_RESET:", "case RN_UC_DIAG:")
        self.assertIn("navi33Card", block)
        self.assertIn("rn_navi33_mes_reset(", block)
        # The Navi 33 branch comes before the Navi 32 reset it keeps away from.
        self.assertLess(block.index("rn_navi33_mes_reset("), block.index("resetQueue("))

    def test_watchdog_uses_the_mes_reset_on_navi33(self):
        block = self.case("case RN_UC_WAIT_SEQ:", "case RN_UC_PRESENT:")
        self.assertIn("rn_navi33_mes_reset(", block)
        self.assertIn("Action::ResetMesQueue", block)

    def test_policy_header_has_no_driver_dependency(self):
        text = POLICY.read_text(encoding="utf-8")
        for forbidden in ("IOKit", "IOService", "kern_probe", "gfx11.h"):
            self.assertNotIn(forbidden, text, msg=forbidden)


if __name__ == "__main__":
    unittest.main()
