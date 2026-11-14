"""Host source audit of the Navi 33 graphics queue: the default boot
path must not touch the graphics queue, the stage must sit behind its boot
argument and behind the policy that allows a graphics queue at all, and the
queue's block must lie in the driver's own area instead of the MES
firmware's."""
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[2]
KERN = ROOT / "RedNavi/kern_probe.cpp"
GFX = ROOT / "RedNavi/gfx11.cpp"
WORKSPACE = ROOT / "RedNavi/rn_mes_workspace.h"

STAGE_START = "// 7. The graphics queue (checkpoint 0.0.80)"
STAGE_END = "// The buffer the GPU computed into"


class Navi33GfxQueueGateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.source = KERN.read_text(encoding="utf-8")
        cls.gfx = GFX.read_text(encoding="utf-8")
        cls.workspace = WORKSPACE.read_text(encoding="utf-8")

    def stage(self):
        head = self.source.index(STAGE_START)
        return self.source[head:self.source.index(STAGE_END, head)]

    def test_the_stage_is_opt_in(self):
        block = self.stage()
        self.assertIn('"rednavi_navi33_gfx_queue"', block)
        self.assertIn("navi33GfxArg == 1", block)
        # The boot argument is read before the queue is mapped.
        self.assertLess(block.index("rednavi_navi33_gfx_queue"),
                        block.index("rn_gfx_queue_map("))

    def test_the_policy_gates_the_stage(self):
        block = self.stage()
        # The policy that allows a graphics queue to exist decides first.
        self.assertIn("report.mayExposeGraphicsQueue", block)
        self.assertLess(block.index("report.mayExposeGraphicsQueue"),
                        block.index("rn_gfx_queue_map("))

    def test_the_stage_is_called_once_and_the_legacy_one_is_untouched(self):
        calls = re.findall(r"rn_gfx_queue_map\(&", self.source)
        self.assertEqual(len(calls), 2)      # the Navi 32 legacy call and the Navi 33 one

    def test_the_map_has_no_navi33_early_return(self):
        head = self.gfx.index("void rn_gfx_queue_map(")
        body = self.gfx[head:self.gfx.index("\n}\n", head)]
        self.assertNotIn("RN_GFXHUB_NAVI33_V3_0) return", body)

    def test_the_navi33_block_is_the_driver_owned_one(self):
        head = self.gfx.index("void rn_gfx_queue_map(")
        body = self.gfx[head:self.gfx.index("\n}\n", head)]
        self.assertIn("rn_mes::kGraphicsBlockDriver", body)
        self.assertIn("rn_mes::kGraphicsBlock", body)
        self.assertIn("RN_GFXHUB_NAVI33_V3_0", body)

    def test_the_driver_block_is_outside_the_firmware_area(self):
        self.assertIn("constexpr uint64_t kFirmwareAreaBytes = 0xA0000;", self.workspace)
        self.assertIn("constexpr uint64_t kGraphicsBlockDriver = kFirmwareAreaBytes;",
                      self.workspace)
        # The block must never lie in the area the MES firmware owns: the
        # compiler refuses the layout if it does.
        self.assertIn('static_assert(kGraphicsBlockDriver >= kFirmwareAreaBytes,',
                      self.workspace)

    def test_the_native_path_validates_the_driver_block(self):
        self.assertIn("rn_mes::validateLayout(workspace, rn_mes::kGraphicsBlockDriver)",
                      self.gfx)
        self.assertIn("nativeNavi33 ? rn_mes::kGraphicsBlockDriver : rn_mes::kGraphicsBlock",
                      self.gfx)

    def test_the_queue_is_offered_to_the_user_client(self):
        block = self.stage()
        # The queue is mapped and passed its self test: from then on the
        # user client may submit to it, the same flag the Navi 32 path sets.
        self.assertIn("gfxQueueOk = gfxResult.step >= 7;", block)
        self.assertLess(block.index("rn_gfx_queue_map("), block.index("gfxQueueOk ="))

    def test_the_status_is_published(self):
        block = self.stage()
        self.assertIn('"navi33-gfx-queue"', block)
        self.assertIn('"navi33-gfx-queue-progress"', block)
        for key in ("step", "add_ok", "hqd_active", "scratch", "write_data",
                    "fence", "csb_dwords", "ok", "block"):
            self.assertIn(f'"{key}"', block)

    def test_the_step_progress_is_published_before_the_step_runs(self):
        head = self.gfx.index("void rn_gfx_queue_map(")
        body = self.gfx[head:self.gfx.index("\n}\n", head)]
        steps = [int(m.group(1)) for m in re.finditer(r"progress\(progressCtx, (\d+)\)", body)]
        self.assertEqual(steps, [1, 2, 3, 4, 5, 6, 7])


if __name__ == "__main__":
    unittest.main()
