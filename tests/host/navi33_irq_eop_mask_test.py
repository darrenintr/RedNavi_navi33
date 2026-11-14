"""The constants of the end-of-pipe machinery of the compute queue must
agree with the register headers of the chip.

The driver keeps the fields of the end-of-pipe registers in
RedNavi/navi33_irq_eop.h, so that they can be tested without a card. The
chip's own header says where the fields are; this audit makes sure the two
do not drift apart.
"""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
HEADER = ROOT / "RedNavi/navi33_irq_eop.h"
CHIP = ROOT / "RedNavi/gc_regs.h"


def chip_defines(text):
    out = {}
    for name, value in re.findall(r"^#define\s+(\w+)\s+(0x[0-9a-fA-F]+)u?$", text, re.M):
        out[name] = int(value, 16)
    return out


def own_constants(text):
    out = {}
    for name, value in re.findall(r"constexpr uint32_t\s+(\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+)u?", text):
        out[name] = int(value, 0)
    return out


class EopFieldMaskTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.chip = chip_defines(CHIP.read_text(encoding="utf-8"))
        cls.own = own_constants(HEADER.read_text(encoding="utf-8"))

    def test_the_chip_header_has_the_fields(self):
        for name in ("CP_HQD_EOP_RPTR__INIT_FETCHER_MASK",
                     "CP_HQD_EOP_RPTR__RPTR_MASK",
                     "CP_HQD_EOP_WPTR__EOP_EMPTY_MASK",
                     "CP_HQD_EOP_WPTR__EOP_AVAIL_MASK"):
            self.assertIn(name, self.chip, msg=name)

    def test_the_constants_of_the_driver_match_the_chip(self):
        self.assertEqual(self.own["kInitFetcher"], self.chip["CP_HQD_EOP_RPTR__INIT_FETCHER_MASK"])
        self.assertEqual(self.own["kRptrMask"], self.chip["CP_HQD_EOP_RPTR__RPTR_MASK"])
        self.assertEqual(self.own["kEopEmpty"], self.chip["CP_HQD_EOP_WPTR__EOP_EMPTY_MASK"])

    def test_the_available_entries_are_counted_from_the_right_shift(self):
        shift = self.chip["CP_HQD_EOP_WPTR__EOP_AVAIL_MASK"].bit_length() - 13
        self.assertEqual(self.own["kEopAvailShift"], shift)

    def test_the_size_of_the_buffer_is_the_one_linux_uses(self):
        # 2048 bytes are 512 dwords, and the register holds 2^(EOP_SIZE+1)
        # dwords: the field is 8 (gfx_v11_0_compute_mqd_init).
        self.assertEqual(self.own["kEopBytes"], 2048)


if __name__ == "__main__":
    unittest.main()
