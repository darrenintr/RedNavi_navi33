"""Host source audit of the Navi 33 VM ladder: the first stage asks the GFX
firmware to invalidate one VMID, and only behind its boot argument."""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "RedNavi/kern_probe.cpp"
GFX = ROOT / "RedNavi/gfx11.cpp"

STAGE_START = "// 8. The GPU VM ladder (checkpoint 0.0.82)"
STAGE_END = "// The buffer the GPU computed into"


class Navi33VmGateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = KERN.read_text(encoding="utf-8")
        cls.gfx = GFX.read_text(encoding="utf-8")

    def stage(self):
        head = self.source.index(STAGE_START)
        return self.source[head:self.source.index(STAGE_END, head)]

    def test_the_stage_is_opt_in(self):
        block = self.stage()
        self.assertIn('"rednavi_navi33_vm"', block)
        self.assertIn("navi33VmArg == 1", block)
        self.assertLess(block.index("rednavi_navi33_vm"),
                        block.index("rn_navi33_vm_invalidate_probe("))

    def test_the_probe_uses_a_vmid_that_nothing_uses(self):
        block = self.stage()
        # VMID 7 is free on this card: the user VMIDs are 1 to 7 and no
        # connection has one yet.
        self.assertRegex(block, r"kProbeVmid\s*=\s*7")

    def test_the_probe_is_called_once(self):
        self.assertEqual(len(re.findall(r"rn_navi33_vm_invalidate_probe\(&",
                                         self.source)), 1)

    def test_the_result_is_published(self):
        block = self.stage()
        self.assertIn('"navi33-vm-invalidate"', block)
        for key in ("vmid", "request", "api_status", "sem_before", "ack_before",
                    "cp_stat_before", "sem_after", "ack_after", "cp_stat_after",
                    "sent", "ack_ok", "ok"):
            self.assertIn(f'"{key}"', block)

    def test_the_probe_reads_the_registers_around_the_request(self):
        head = self.gfx.index("int rn_navi33_vm_invalidate_probe(")
        body = self.gfx[head:self.gfx.index("\n}\n", head)]
        self.assertLess(body.index("semBefore ="), body.index("mesSendLate("))
        self.assertLess(body.index("mesSendLate("), body.index("semAfter ="))
        self.assertIn("regGCVM_INVALIDATE_ENG17_ACK", body)
        self.assertIn("regCP_STAT", body)


if __name__ == "__main__":
    unittest.main()
