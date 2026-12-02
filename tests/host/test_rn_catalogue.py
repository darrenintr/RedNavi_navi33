import contextlib
import io
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from tools import rn_catalogue


class ConformanceGateTest(unittest.TestCase):
    def test_software_variant_failure_overrides_section(self):
        case = {"id": "swvk.depth-blit", "run": {"software_vulkan": "depth-blit"}}

        def suite(*args, log, **kwargs):
            log.write(b"== depth-blit (RN_MTL_GPU_BLITS=0)\ndepth-blit (RN_MTL_GPU_BLITS=0): FAILED (1)\n")
            return 1, 0

        inputs = dict.fromkeys(("RN_SWIFTSHADER_ICD", "RN_AIR_TRANSLATOR_DIR", "RN_AIR_PINNED_TRANSLATOR_DIR"), "fixture")
        with tempfile.TemporaryDirectory() as out, patch.dict("os.environ", inputs), patch.object(rn_catalogue, "sh", suite):
            results, status = rn_catalogue.run_software_vulkan([case], out, {}, set())
        self.assertEqual(status, 1)
        self.assertEqual(results[case["id"]]["status"], "fail")

    def test_late_hardware_failure_overrides_pass(self):
        case = {"id": "hw.offscreen.iosurface-cpu-blit", "run": {"preflight": "iosurface-cpu-blit"}}

        def suite(command, *, log, **kwargs):
            if command.startswith("make "):
                return 0, 0
            log.write(b"PASS iosurface-cpu-blit\nFAIL iosurface-cpu-blit performed an unnecessary GPU copy\n")
            return 1, 0

        with tempfile.TemporaryDirectory() as out, patch.object(rn_catalogue, "sh", suite):
            results, status = rn_catalogue.run_hardware_offscreen([case], out, {}, set(), "build/Release")
        self.assertEqual(status, 1)
        self.assertEqual(results[case["id"]]["status"], "fail")

    def test_suite_exit_can_fail_the_lane_without_a_case_deviation(self):
        with tempfile.TemporaryDirectory() as out:
            args = SimpleNamespace(lane="software-vulkan", case=["swvk.visibility"], out=out)
            results = {"swvk.visibility": {"status": "pass"}}
            with patch.object(rn_catalogue, "run_software_vulkan", return_value=(results, 1)), \
                    patch.object(rn_catalogue, "capture_environment", return_value={}), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(rn_catalogue.cmd_run(args), 1)
            report = json.loads((Path(out) / "results-software-vulkan-latest.json").read_text())
        self.assertEqual(report["gate_exit_status"], 1)
        self.assertEqual(report["cases"]["swvk.visibility"]["status"], "pass")
        self.assertEqual(report["deviations"], [])

    def test_host_gate_failure_does_not_run_leftover_binaries(self):
        case = next(c for c in rn_catalogue.load_json(rn_catalogue.CATALOGUE)["cases"] if c["lane"] == "host")
        with tempfile.TemporaryDirectory() as out:
            args = SimpleNamespace(lane="host", case=[case["id"]], out=out, skip_gate=False)
            with patch.object(rn_catalogue, "sh", return_value=(2, 0)), patch.object(rn_catalogue, "run_host") as run_host, \
                    patch.object(rn_catalogue, "capture_environment", return_value={}), \
                    contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(rn_catalogue.cmd_run(args), 1)
                run_host.assert_not_called()
            report = json.loads((Path(out) / "results-host-latest.json").read_text())
        self.assertEqual(report["gate_exit_status"], 2)
        self.assertEqual(report["cases"][case["id"]]["status"], "error")

    def test_unknown_case_refuses_to_produce_evidence(self):
        args = SimpleNamespace(lane="software-vulkan", case=["swvk.unknown"])
        with contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(rn_catalogue.cmd_run(args), 2)
        self.assertIn("swvk.unknown", output.getvalue())
