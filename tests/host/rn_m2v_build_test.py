# SPDX-License-Identifier: BSD-3-Clause
"""Exercise output selection with temporary paths and no GPU or install step."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
LEGACY = ROOT / "tools/rn_mtl_legacy_output.sh"


class MetalBuildTest(unittest.TestCase):
    def test_backend_selection(self):
        with tempfile.TemporaryDirectory() as td:
            adapter = Path(td) / "rn-m2v"
            adapter.mkdir()

            def selection(*args):
                env = os.environ.copy()
                for key in ("MAKEFLAGS", "MFLAGS", "MAKEOVERRIDES", "RN_MTL_BACKEND",
                            "RN_MTL_OFFSCREEN_TEST", "RN_MTL_CARET_BENCH", "RN_MTL_FSR314"):
                    env.pop(key, None)
                result = subprocess.run(
                    ["make", "--no-print-directory", "-s", "-f", "Makefile", "-f", "-",
                     "print-rn-backend", f"RN_M2V_DIR={adapter}", *args], cwd=ROOT, env=env,
                    input="print-rn-backend:\n\t@echo $(RN_MTL_BACKEND)\n",
                    text=True, capture_output=True, check=True)
                return result.stdout.strip().splitlines()[-1]

            self.assertEqual(selection(), "legacy")
            (adapter / "tools").mkdir()
            (adapter / "tools/build-display.sh").touch()
            self.assertEqual(selection(), "m2v")
            self.assertEqual(selection("RN_MTL_BACKEND=legacy"), "legacy")
            self.assertEqual(selection("RN_MTL_OFFSCREEN_TEST=1"), "legacy")

    def test_default_and_display_transport_builds_stay_separate(self):
        def recipe(target):
            return subprocess.check_output(
                ["make", "--no-print-directory", "-n", "-o", "test-m2v", target,
                 "RN_M2V_DCN_TARGETS=1", "OUT=build/staging"], cwd=ROOT, text=True)

        default = recipe("mtl-m2v")
        self.assertIn("RN_M2V_DCN_TARGETS=0", default)
        self.assertIn('"build/staging/m2v"', default)
        transport = recipe("mtl-m2v-p0")
        self.assertIn("RN_M2V_DCN_TARGETS=1", transport)
        self.assertIn('"build/staging/m2v-p0"', transport)

    @unittest.skipUnless(shutil.which("shasum"), "shasum required")
    def test_legacy_receipt_rejects_modified_and_external_bundles(self):
        with tempfile.TemporaryDirectory() as td:
            bundle = Path(td) / "RedNaviMTLDriver.bundle"
            mac = bundle / "Contents/MacOS"
            mac.mkdir(parents=True)
            binary = mac / "RedNaviMTLDriver"
            binary.write_bytes(b"original")
            (mac.parent / "Info.plist").write_bytes(b"version")

            def accepts(op):
                return subprocess.run(["sh", LEGACY, op, bundle], capture_output=True).returncode == 0

            self.assertFalse(accepts("check"))
            self.assertTrue(accepts("record"))
            self.assertTrue(accepts("check"))
            binary.write_bytes(b"old")
            self.assertFalse(accepts("check"))
            binary.write_bytes(b"original")
            (mac / "librn_m2v.dylib").touch()
            self.assertFalse(accepts("record"))
            self.assertFalse(accepts("check"))

    def test_failed_build_preserves_the_previous_candidate(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            adapter = root / "external"
            (adapter / "tools").mkdir(parents=True)
            (adapter / "tools/build-display.sh").write_text("exit 42\n")
            output = root / "m2v"
            (output / "previous").mkdir(parents=True)
            (output / "signed").symlink_to("previous")
            (root / ".mtl-legacy-ready").touch()
            result = subprocess.run(["bash", ROOT / "tools/rn_m2v_build.sh", adapter, output, "1"],
                                    capture_output=True)
            self.assertEqual(result.returncode, 42)
            self.assertEqual((output / "signed").resolve(), (output / "previous").resolve())
            self.assertFalse((root / ".mtl-legacy-ready").exists())


if __name__ == "__main__":
    unittest.main()
