# SPDX-License-Identifier: BSD-3-Clause
"""Regression checks for pinned build inputs and version metadata (ADA-016/039/060)."""

import os
import re
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def read(path):
    with open(os.path.join(ROOT, path), errors="replace") as f:
        return f.read()


class VulkanHeadersPinTest(unittest.TestCase):
    """ADA-060: every workflow fetches the same pinned Vulkan-Headers, and the pin
    is new enough for the declarations the Metal bundle uses (VP9 decode, shader FMA)."""

    def test_all_workflows_share_one_pin(self):
        workflow_dir = os.path.join(ROOT, ".github", "workflows")
        refs = {}
        for name in sorted(os.listdir(workflow_dir)):
            if not name.endswith((".yml", ".yaml")):
                continue
            text = read(os.path.join(".github", "workflows", name))
            for m in re.finditer(r"repository:\s*KhronosGroup/Vulkan-Headers\s*\n\s*ref:\s*([0-9a-f]{40})\s*#\s*(v\d+\.\d+\.\d+)", text):
                refs.setdefault(m.group(1), set()).add((name, m.group(2)))
        self.assertTrue(refs, "no pinned Vulkan-Headers checkout found in any workflow")
        self.assertEqual(1, len(refs), "workflows disagree on the Vulkan-Headers pin: %s" % refs)
        versions = {v for uses in refs.values() for _, v in uses}
        self.assertEqual(1, len(versions), "the same commit cannot be two versions: %s" % versions)
        minor = int(next(iter(versions)).split(".")[1])
        self.assertGreaterEqual(minor, 4, "the pin must be at least v1.4.x for VP9 decode and shader FMA declarations")

    def test_no_stale_v13_pin(self):
        workflow_dir = os.path.join(ROOT, ".github", "workflows")
        for name in sorted(os.listdir(workflow_dir)):
            if not name.endswith((".yml", ".yaml")):
                continue
            text = read(os.path.join(".github", "workflows", name))
            self.assertNotIn("v1.3.296", text, "%s carries the stale v1.3.296 pin" % name)


class WireVersionDocTest(unittest.TestCase):
    """ADA-039: bridge documentation must not hardcode a wire version that can
    disagree with the authority header; it references RN_UAPI_VERSION symbolically."""

    def test_readme_has_no_hardcoded_wire_version(self):
        readme = read("mesa-bridge/README.md")
        self.assertNotRegex(readme, r"\bv1[0-9]+\b",
            "mesa-bridge/README.md hardcodes a wire version; it must reference RN_UAPI_VERSION symbolically")
        self.assertIn("RN_UAPI_VERSION", readme)

    def test_refresh_patch_copies_authority_header(self):
        tool = read("mesa-bridge/refresh_patch.py")
        self.assertIn('"rn_uapi.h"', tool, "refresh_patch.py must refresh the wire header copy from RedNavi/rn_uapi.h")


class CacheBudgetIdentityTest(unittest.TestCase):
    """ADA-016: no cache-budget path may key on the executable's name."""

    def test_budget_functions_have_no_identity_input(self):
        src = read("RedNaviMTL/rn_vk.c")
        for fn in ("configure_vk_env", "rn_vk_cache_budget", "image_cache_limit"):
            m = re.search(r"static [^\n]*\b%s\([^)]*\)[^;{]*\{(.*?)\n\}" % fn, src, re.S)
            self.assertIsNotNone(m, "%s not found" % fn)
            self.assertNotRegex(m.group(1), r"progname|getprogname|prog\b",
                "%s must not read the executable identity" % fn)


if __name__ == "__main__":
    unittest.main()
