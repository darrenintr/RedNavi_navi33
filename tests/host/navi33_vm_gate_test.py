"""Host source audit of the Navi 33 VM ladder: the first stage asks the GFX
firmware to invalidate one VMID, and only behind its boot argument.

The ladder runs three attempts in one boot, so that one boot answers three
questions at once: whether the MES path works at all (the attempt before the
graphics queue, with a VMID inside the mask the MES was told the hub has),
whether the graphics queue takes the MES down (the same VMID after it), and
whether the VMID has to be inside that mask (a VMID outside it, last, so that
a firmware that waits for an acknowledge that never comes cannot take the
other two attempts with it).
"""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "RedNavi/kern_probe.cpp"
GFX = ROOT / "RedNavi/gfx11.cpp"

STAGE_START = "// 8. The GPU VM ladder (checkpoint 0.0.82)"
STAGE_END = "// The buffer the GPU computed into"
GATE = "if (navi33VmEnabled) {"


def block_at(source, start):
    """The text of the braced block that starts at or after the index."""
    head = source.index("{", start)
    depth = 0
    for i in range(head, len(source)):
        if source[i] == "{":
            depth += 1
        elif source[i] == "}":
            depth -= 1
            if depth == 0:
                return source[head:i + 1]
    raise AssertionError("unbalanced braces")


class Navi33VmGateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = KERN.read_text(encoding="utf-8")
        cls.gfx = GFX.read_text(encoding="utf-8")
        cls.calls = [m.start() for m in
                     re.finditer(r"rn_navi33_vm_invalidate_probe\(&", cls.source)]

    def stage(self):
        head = self.source.index(STAGE_START)
        return self.source[head:self.source.index(STAGE_END, head)]

    def guarded_blocks(self):
        return [block_at(self.source, m.start())
                for m in re.finditer(re.escape(GATE), self.source)]

    def test_the_ladder_is_opt_in(self):
        # The boot argument is read once, and every attempt waits for it.
        self.assertEqual(
            len(re.findall(r'PE_parse_boot_argn\("rednavi_navi33_vm"', self.source)), 1)
        parse = self.source.index('PE_parse_boot_argn("rednavi_navi33_vm"')
        # The argument has to be exactly 1 to turn the ladder on.
        self.assertRegex(self.source[parse:parse + 400], r"vmArg == 1u?")
        for call in self.calls:
            self.assertGreater(call, parse)

    def test_every_attempt_is_inside_the_gate(self):
        blocks = self.guarded_blocks()
        # Two blocks: the write of one register through the firmware and the
        # attempt of the ladder, which runs after the graphics queue.
        self.assertEqual(len(blocks), 2)
        for call in self.calls:
            self.assertTrue(
                any(call - self.source.index(b) < len(b) and
                    self.source.index(b) <= call for b in blocks),
                "an invalidate attempt runs outside the boot argument gate",
            )

    def test_the_probe_uses_a_vmid_that_nothing_uses(self):
        block = self.stage()
        # VMID 9 is free on this card: it is inside the mask the MES was told
        # the hub has (0xff00, the value Linux reports for this card) and no
        # connection has one yet.
        self.assertRegex(block, r"kProbeVmid\s*=\s*9")

    def test_the_probe_is_called_a_bounded_number_of_times(self):
        # One attempt, and it runs after the graphics queue: a frame that the
        # firmware does not finish takes the scheduler with it.
        self.assertEqual(len(self.calls), 1)
        self.assertLess(self.source.index("navi33-vm-invalidate"),
                        self.source.index("// The buffer the GPU computed into"))

    def test_the_result_is_published(self):
        block = self.stage()
        for name in ("navi33-vm-invalidate", "navi33-mes-wreg"):
            self.assertIn(f'"{name}"', self.source)
        head = self.source.index("static void publishVmInvalidate(")
        helper = self.source[head:self.source.index("\n}\n", head)]
        for key in ("vmid", "request", "api_status", "sem_before", "ack_before",
                    "cp_stat_before", "sem_after", "ack_after", "cp_stat_after",
                    "sent", "ack_ok", "ok", "ctx_valid", "mem_valid",
                    "frame_submitted", "query_submitted", "seq", "fence_before",
                    "fence_after", "polls", "sched_rptr_before",
                    "sched_rptr_after", "mes_pc", "range_lo", "range_hi",
                    "req_offset", "ack_offset"):
            self.assertIn(f'"{key}"', helper)

    def test_the_frame_carries_the_absolute_offsets(self):
        # The firmware writes the offset it is given into the register file
        # of the hub, so the frame has to carry the absolute offset of the
        # request and of the acknowledge (the base of the segment from the
        # discovery plus the offset inside it), the way Linux hands them over
        # in SOC15_REG_OFFSET. The offset inside the segment alone sends the
        # write to another register and the wait never ends.
        head = self.gfx.index("int rn_navi33_vm_invalidate_probe(")
        body = self.gfx[head:self.gfx.index("\n}\n", head)]
        self.assertIn("rn_navi33_gc_offset(", body)
        self.assertIn("fillFrame(&frame, vmid, reqOffset, ackOffset)", body)
        header = (ROOT / "RedNavi/navi33_vm_invalidate.h").read_text(encoding="utf-8")
        self.assertIn("uint32_t reqOffset, uint32_t ackOffset", header)
        self.assertNotIn("kReqOffset", header)

    def test_the_probe_reads_the_registers_around_the_request(self):
        head = self.gfx.index("int rn_navi33_vm_invalidate_probe(")
        body = self.gfx[head:self.gfx.index("\n}\n", head)]
        self.assertLess(body.index("semBefore ="), body.index("mesSendLate("))
        self.assertLess(body.index("mesSendLate("), body.index("semAfter ="))
        self.assertIn("regGCVM_INVALIDATE_ENG17_ACK", body)
        self.assertIn("regCP_STAT", body)


if __name__ == "__main__":
    unittest.main()
