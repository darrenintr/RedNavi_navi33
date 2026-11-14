"""Host source audit of the Navi 33 interrupt owner: the default boot
path must not touch the interrupt registers, the setup must follow the
policy, and only the owner may end a wait for a fence on the hardware
interrupt."""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "RedNavi/kern_probe.cpp"
GFX = ROOT / "RedNavi/gfx11.cpp"
POLICY = ROOT / "RedNavi/navi33_irq_owner.h"
EOP = ROOT / "RedNavi/navi33_irq_eop.h"
UAPI = ROOT / "RedNavi/rn_uapi.h"


class IrqOwnerGateSourceTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = KERN.read_text(encoding="utf-8")
        cls.gfx = GFX.read_text(encoding="utf-8")

    def case(self, start, end):
        head = self.source.index(start)
        return self.source[head:self.source.index(end, head)]

    def test_policy_header_is_included(self):
        self.assertIn('#include "navi33_irq_owner.h"', self.source)

    def test_the_owner_is_opt_in(self):
        block = self.case("bool RedNaviProbe::setupNavi33IrqOwner()",
                           "void RedNaviProbe::publishNavi33Irq()")
        self.assertIn('"rednavi_navi33_irq"', block)
        # The boot argument is the gate, and it is checked before anything
        # else happens: a boot without it never touches the card.
        self.assertIn("if (!optIn) return false;", block)

    def test_the_owner_is_set_up_once_and_after_the_queue(self):
        # The setup is called in one place only: the native path, after the
        # compute that mapped the queue.
        calls = [m.start() for m in re.finditer(r"setupNavi33IrqOwner\(\)", self.source)]
        self.assertEqual(len(calls), 3)          # the declaration, the definition and the one call
        block = self.case("setupNavi33IrqOwner();", "bringupInput.rs64Configured")
        self.assertIn("bringupInput.interruptOwnerVerified = navi33IrqOwner;", block)

    def test_the_policy_decides_the_order_of_the_setup(self):
        # The driver does not ask the policy whether it may own the interrupt
        # before the ring exists: the policy says which step comes next, and
        # the driver walks those steps in that order.
        block = self.case("bool RedNaviProbe::setupNavi33IrqOwner()",
                           "void RedNaviProbe::publishNavi33Irq()")
        self.assertIn("rn_navi33::irq_owner::nextAction", block)
        self.assertNotIn("irq_owner::inspect", block)
        self.assertIn("Action::MapTheRing", block)
        self.assertIn("Action::LookForASource", block)
        self.assertIn("Action::ProgramTheHardware", block)
        self.assertIn("Action::Done", block)
        # And the steps come in the order of the policy.
        self.assertLess(block.index("Action::MapTheRing"),
                        block.index("Action::LookForASource"))
        self.assertLess(block.index("Action::LookForASource"),
                        block.index("Action::ProgramTheHardware"))

    def test_a_missing_platform_source_does_not_stop_the_owner(self):
        block = self.case("case rn_navi33::irq_owner::Action::LookForASource: {",
                           "case rn_navi33::irq_owner::Action::ProgramTheHardware: {")
        self.assertIn("chooseSource", block)
        self.assertIn("input.sourceLookedUp = true;", block)
        self.assertIn("input.sourceAttached = true;", block)
        # A card without an interrupt source is not a failure: the owner is
        # the ring of the interrupt handler, and the card writes into it.
        self.assertNotIn("return false;", block)

    def test_the_owner_is_published_whatever_happens(self):
        block = self.case("bool RedNaviProbe::setupNavi33IrqOwner()",
                           "void RedNaviProbe::publishNavi33Irq()")
        # every way out of the setup publishes the telemetry
        self.assertGreaterEqual(block.count("publishNavi33Irq();"), 5)
        pub = self.case("void RedNaviProbe::publishNavi33Irq()", "class IOAccelRedNaviClient")
        for key in ('"reason"', '"step"', '"platform"', '"source_type"', '"type0"', '"type7"',
                    '"ent0"', '"ent7"', '"cli_gfx"', '"cli_vmc"', '"cli_cp"',
                    '"eop_wptr"', '"eop_buf0"', '"eop_buf3"', '"entry_ms"', '"wait_ms"'):
            self.assertIn(key, pub)

    def test_the_interrupt_registers_are_written_in_one_place_only(self):
        calls = [m.start() for m in re.finditer(r"rn_navi33_irq_owner_enable\(", self.source)]
        self.assertEqual(len(calls), 1)
        self.assertIn("int rn_navi33_irq_owner_enable(", self.gfx)

    def test_the_wait_is_served_by_the_hardware(self):
        block = self.case("case RN_UC_WAIT_SEQ:", "case RN_UC_PRESENT:")
        self.assertIn("rn_navi33::irq_owner::waitPlan", block)
        self.assertIn("gpuOwner->navi33IrqPlatform", block)
        # Two signals: the entries the card wrote into the ring of the
        # interrupt handler, and the message the platform delivered.
        self.assertIn("plan.watchRing", block)
        self.assertIn("plan.watchPlatform", block)
        self.assertIn("gpuOwner->navi33IrqDrainRing()", block)
        self.assertIn("o->served_by_irq = servedByIrq;", block)
        # The owner is asked for first: without it the wait polls the fence.
        self.assertLess(block.index("gpuOwner->navi33IrqOwner"),
                        block.index("seqDone(fenceWord(ring), in->seq)"))

    def test_the_legacy_ih_path_is_not_used_on_navi33(self):
        block = self.case("bool RedNaviProbe::setupNavi33IrqOwner()",
                           "void RedNaviProbe::publishNavi33Irq()")
        self.assertNotIn("rn_ih_enable(", block)
        self.assertNotIn("rn_vram_wr32(", block)

    def test_the_end_of_pipe_machinery_is_armed_after_the_ring(self):
        block = self.case("case rn_navi33::irq_owner::Action::ProgramTheHardware: {",
                           "case rn_navi33::irq_owner::Action::Done:")
        self.assertIn("rn_navi33_irq_eop_arm", block)
        self.assertIn("rn_navi33_irq_owner_enable", block)
        # The ring first: rn_navi33_irq_owner_enable clears the whole result
        # it is given, so the state of the end-of-pipe machinery has to be
        # filled in after it, or the telemetry says the machinery was never
        # armed.
        self.assertLess(block.index("rn_navi33_irq_owner_enable"),
                        block.index("rn_navi33_irq_eop_arm"))

    def test_the_end_of_pipe_buffer_is_a_page_of_its_own(self):
        block = self.case("case rn_navi33::irq_owner::Action::ProgramTheHardware: {",
                           "case rn_navi33::irq_owner::Action::Done:")
        # The workspace of the firmware has structures of its own: the buffer
        # of the queue must not lie there.
        self.assertIn("createNavi33HostBo(rn_navi33::irq_eop::kEopBytes)", block)
        self.assertNotIn("queue.eop.offset", block)
        self.assertNotIn("+ 0x4000", block)

    def test_the_fetcher_starts_in_the_queue_context(self):
        # The state of the fetcher travels in the queue context, so that the
        # firmware loads a queue whose machinery is armed.
        self.assertIn("rn_navi33::irq_eop::startFetcher", self.gfx)
        self.assertIn("regCP_HQD_EOP_RPTR", self.gfx)
        self.assertIn("mqdOff + 168 * 4", self.gfx)

    def test_the_fence_asks_for_the_interrupt_when_the_owner_is_up(self):
        # Linux asks for the interrupt in every driver fence (amdgpu_fence.c:
        # flags | AMDGPU_FENCE_FLAG_INT), and gfx_v11_0_ring_emit_fence puts
        # INT_SEL 2 into the packet, "send interrupt after write confirm".
        # The packet that writes the fence of a job on the compute queue asks
        # for it too, but only when the driver owns the interrupt: a boot
        # without rednavi_navi33_irq=1 keeps the old packet.
        head = self.gfx.index("static int computeSubmitLocked")
        block = self.gfx[head:self.gfx.index("int rn_compute_submit_ib", head)]
        self.assertIn("releaseMemIntSel(gNavi33IrqOwned)", block)
        self.assertIn("releaseMemIntSel", self.gfx)
        # The flag follows the hardware: nothing is asked for until the
        # machinery of the queue is armed.
        self.assertIn("gNavi33IrqOwned = false;", self.gfx)
        self.assertIn("gNavi33IrqOwned = true;", self.gfx)
        # And the policy is pure: it decides, the driver applies it.
        self.assertIn("releaseMemIntSel", POLICY.read_text(encoding="utf-8"))

    def test_the_end_of_pipe_header_has_no_driver_dependency(self):
        text = EOP.read_text(encoding="utf-8")
        for forbidden in ("IOKit", "IOService", "kern_probe", "gfx11.h"):
            self.assertNotIn(forbidden, text, msg=forbidden)

    def test_the_telemetry_publishes_the_end_of_pipe_machinery(self):
        pub = self.case("void RedNaviProbe::publishNavi33Irq()", "class IOAccelRedNaviClient")
        for key in ('"eop_base_lo"', '"eop_base_hi"', '"eop_control"', '"eop_fetch"', '"eop_armed"',
                    '"eop_buf8"', '"eop_buf15"', '"eop_hw_base_lo"', '"eop_hw_base_hi"',
                    '"eop_hw_control"'):
            self.assertIn(key, pub)

    def test_policy_header_has_no_driver_dependency(self):
        text = POLICY.read_text(encoding="utf-8")
        for forbidden in ("IOKit", "IOService", "kern_probe", "gfx11.h"):
            self.assertNotIn(forbidden, text, msg=forbidden)

    def test_the_uapi_carries_the_new_method(self):
        text = UAPI.read_text(encoding="utf-8")
        self.assertIn("#define RN_UAPI_VERSION 14", text)
        self.assertIn("RN_UC_IRQ_STATE = 23", text)
        self.assertIn("struct rn_uc_irq_state", text)
        self.assertIn("served_by_irq", text)


if __name__ == "__main__":
    unittest.main()
