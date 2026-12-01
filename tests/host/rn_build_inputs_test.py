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


class PortableBackendTest(unittest.TestCase):
    """ADA-059: rn_vk.c is compiled by the Linux sanitizer harnesses, so every
    macOS-only include must sit behind an Apple preprocessor guard."""

    MACOS_ONLY = ("mach/", "dispatch/", "os/", "IOKit", "IOSurface", "TargetConditionals", "CoreFoundation")

    def test_macos_includes_are_guarded(self):
        src = read("RedNaviMTL/rn_vk.c")
        depth = []  # stack of (kind, is_apple_guard)
        for lineno, line in enumerate(src.splitlines(), 1):
            stripped = line.strip()
            if re.match(r"#\s*if", stripped):
                apple = bool(re.search(r"defined\s*\(\s*__APPLE__\s*\)|^#\s*ifdef\s+__APPLE__\b", stripped))
                depth.append(apple)
                continue
            if re.match(r"#\s*endif", stripped):
                if depth:
                    depth.pop()
                continue
            if re.match(r"#\s*else", stripped):
                if depth:
                    depth[-1] = not depth[-1] if depth[-1] else False
                continue
            m = re.match(r'#\s*include\s*[<"]([^>"]+)[>"]', stripped)
            if m and any(m.group(1).startswith(t) or t in m.group(1) for t in self.MACOS_ONLY):
                self.assertTrue(any(depth),
                    "rn_vk.c:%d includes macOS-only <%s> outside an __APPLE__ guard" % (lineno, m.group(1)))

    def test_no_unconditional_mach_time_include(self):
        src = read("RedNaviMTL/rn_vk.c")
        self.assertNotRegex(src, r"(?m)^#include <mach/mach_time.h>\s*$",
            "the audit finding itself: mach_time.h must never again be unconditional")


class SanitizerJobTest(unittest.TestCase):
    """ADA-059 removal gate: the pipeline and descriptor-pool sanitizer harnesses
    must run on a clean Linux runner in CI."""

    def test_linux_sanitizer_job_exists(self):
        wf = read(".github/workflows/navi33-m6-integration.yml")
        self.assertIn("runs-on: ubuntu-latest", wf)
        self.assertIn("fsanitize=address,undefined", wf)
        self.assertIn("test-metal-pipeline", wf)
        self.assertIn("test-metal-descriptor-pool", wf)

    def test_harnesses_include_rnvk(self):
        for harness in ("tests/host/metal_pipeline_test.c", "tests/host/metal_descriptor_pool_test.c"):
            src = read(harness)
            self.assertIn("rn_vk.c", src, "%s must include the backend it sanitizes" % harness)


if __name__ == "__main__":
    unittest.main()
