# SPDX-License-Identifier: BSD-3-Clause
"""Regression checks for test-admission policy (ADA-004, ADA-025)."""

import os
import re
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def read(path):
    with open(os.path.join(ROOT, path), errors="replace") as f:
        return f.read()


class OffscreenTestAdmissionTest(unittest.TestCase):
    """ADA-004: the harness admission exception belongs only to the isolated
    offscreen-test bundle; the release bundle must exclude RN_MTL_OFFSCREEN_TEST."""

    def test_test_flag_only_in_conditional_block(self):
        makefile = read("Makefile")
        m = re.search(r"ifeq \(\$\(RN_MTL_OFFSCREEN_TEST\),1\)(.*?)endif", makefile, re.S)
        self.assertIsNotNone(m, "the offscreen-test flag must be conditional")
        self.assertIn("-DRN_MTL_OFFSCREEN_TEST", m.group(1))
        outside = makefile[:m.start()] + makefile[m.end():]
        self.assertNotIn("-DRN_MTL_OFFSCREEN_TEST", outside,
            "the test flag must never be set outside the RN_MTL_OFFSCREEN_TEST=1 conditional")

    def test_default_test_flags_empty(self):
        makefile = read("Makefile")
        self.assertRegex(makefile, r"(?m)^MTL_TEST_FLAGS :=\s*$",
            "the default build must compile the bundle without test flags")

    def test_preflight_identity_swap_only_under_flag(self):
        makefile = read("Makefile")
        for line in makefile.splitlines():
            if "RedNaviMTLPreflight" in line:
                self.assertIn('$(RN_MTL_OFFSCREEN_TEST)" = 1', line,
                    "the preflight bundle identity swap must be conditioned on the test flag")

    def test_desktop_preflight_builds_release_without_flag(self):
        makefile = read("Makefile")
        m = re.search(r"(?m)^test-metal-desktop:\n((?:\t[^\n]*\n)+)", makefile)
        self.assertIsNotNone(m)
        self.assertIn("RN_MTL_OFFSCREEN_TEST=0", m.group(1),
            "the desktop preflight must build the release bundle with the test flag explicitly off")

    def test_harness_admission_is_guarded_and_optin(self):
        src = read("RedNaviMTL/compute.m")
        m = re.search(r"#ifdef RN_MTL_OFFSCREEN_TEST(.*?)#endif", src, re.S)
        self.assertIsNotNone(m, "harness admission must be inside the test-flag ifdef")
        block = m.group(1)
        self.assertIn("mtl_init_harness", block)
        self.assertIn("ca_renderer_test", block)
        self.assertIn('getenv("RN_METAL_COMPUTE")', block,
            "harness admission must require the explicit environment opt-in")
        # No harness name may gate anything outside the guarded blocks. Line
        # comments may mention them (they document behavior), so strip those.
        stripped = re.sub(r"//[^\n]*", "", src)
        guarded = []
        for block in re.finditer(r"#ifdef RN_MTL_OFFSCREEN_TEST(.*?)#endif", stripped, re.S):
            guarded.append((block.start(), block.end()))
        outside = list(stripped)
        for a, b in guarded:
            outside[a:b] = " "
        outside = "".join(outside)
        self.assertNotIn('"mtl_init_harness"', outside)
        self.assertNotIn('"ca_renderer_test"', outside)


class DisplayTestScriptTest(unittest.TestCase):
    """ADA-025: the desktop A/B test is an explicitly invoked, bounded operation
    with documented rollback; nothing may select production use from process names."""

    def test_explicit_mode_required(self):
        script = read("scripts/rn_test_display.sh")
        self.assertIn("${1:?usage:", script, "the script must refuse invocation without an explicit mode")

    def test_bounded_with_rollback(self):
        script = read("scripts/rn_test_display.sh")
        self.assertIn("RN_DISPLAY_TEST_LIMIT", script, "the test must be time-bounded")
        self.assertIn("accept", script, "the rollback is lifted only by an explicit accept")
        self.assertIn("reboot-to-cpu", script, "the direct test documents its recovery path")

    def test_direct_test_requires_preflight(self):
        script = read("scripts/rn_test_display.sh")
        self.assertIn("preflight has not passed", script,
            "the direct display trial must refuse without a passed preflight for this boot and bundle")

    def test_no_process_name_production_selection(self):
        script = read("scripts/rn_test_display.sh")
        self.assertNotIn("getprogname", script)
        # WindowServer observation is the only process lookup the test may do.
        for line in script.splitlines():
            if "pgrep" in line:
                self.assertIn("WindowServer", line, "pgrep may only observe WindowServer, not select production use")


if __name__ == "__main__":
    unittest.main()
