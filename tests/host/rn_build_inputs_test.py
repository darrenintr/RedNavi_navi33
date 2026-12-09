# SPDX-License-Identifier: BSD-3-Clause
"""Regression checks for pinned build inputs and version metadata (ADA-016/039/060)."""

import os
import re
import subprocess
import tempfile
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


class AirTranslatorPackagingTest(unittest.TestCase):
    """ADA-037: native translator bundles must not depend on a local LLVM path
    default and must emit a reproducible AIR input manifest."""

    def test_makefile_does_not_default_llvm_to_local_shared_path(self):
        mk = read("Makefile")
        self.assertNotRegex(mk, r"(?m)^RN_LLVM_DIR\s*\?=\s*/Users/Shared/",
            "Makefile must not default RN_LLVM_DIR to a machine-local /Users/Shared path")
        self.assertIn("RN_AIR_LEGACY_LLVM ?= 0", mk)
        self.assertIn("ifeq ($(RN_AIR_LEGACY_LLVM),1)", mk)
        self.assertIn("tools/rn_air_manifest.sh", mk)

    def test_air_manifest_script_records_native_legacy_and_none_modes(self):
        script = os.path.join(ROOT, "tools", "rn_air_manifest.sh")
        with tempfile.TemporaryDirectory() as td:
            air_dir = os.path.join(td, "air")
            vk_dir = os.path.join(td, "vk")
            os.makedirs(air_dir)
            os.makedirs(vk_dir)

            # None mode (no translator staged)
            out_none = os.path.join(td, "none.txt")
            subprocess.run(["/bin/sh", script, air_dir, vk_dir, "none", "0", out_none], check=True)
            with open(out_none, encoding="utf-8") as f:
                txt = f.read()
            self.assertIn("mode=none", txt)
            self.assertIn("translator=unavailable", txt)
            self.assertNotIn("staged name=libLLVM.dylib", txt)

            # Native mode (only librn_air2spirv.dylib, no libLLVM.dylib)
            with open(os.path.join(air_dir, "librn_air2spirv.dylib"), "wb") as f:
                f.write(b"native-air-translator")
            with open(os.path.join(vk_dir, "librn_air2spirv.dylib"), "wb") as f:
                f.write(b"native-air-translator-signed")
            out_native = os.path.join(td, "native.txt")
            subprocess.run(["/bin/sh", script, air_dir, vk_dir, "native", "0", out_native], check=True)
            with open(out_native, encoding="utf-8") as f:
                txt = f.read()
            self.assertIn("mode=native", txt)
            self.assertIn("legacy_llvm_shim=0", txt)
            self.assertRegex(txt, r"source name=librn_air2spirv\.dylib sha256=[0-9a-f]{64}")
            self.assertRegex(txt, r"staged name=librn_air2spirv\.dylib sha256=[0-9a-f]{64}")
            self.assertNotIn("libLLVM.dylib", txt)

            # Legacy mode (librn_air2spirv.dylib + libLLVM.dylib + llvm-dis)
            for extra in ("libLLVM.dylib", "llvm-dis", "spirv-val"):
                with open(os.path.join(vk_dir, extra), "wb") as f:
                    f.write(extra.encode())
            out_legacy = os.path.join(td, "legacy.txt")
            subprocess.run(["/bin/sh", script, air_dir, vk_dir, "legacy", "1", out_legacy], check=True)
            with open(out_legacy, encoding="utf-8") as f:
                txt = f.read()
            self.assertIn("mode=legacy", txt)
            self.assertIn("legacy_llvm_shim=1", txt)
            self.assertRegex(txt, r"staged name=libLLVM\.dylib sha256=[0-9a-f]{64}")
            self.assertRegex(txt, r"staged name=llvm-dis sha256=[0-9a-f]{64}")
            self.assertRegex(txt, r"staged name=spirv-val sha256=[0-9a-f]{64}")


class SharedSurfaceOwnershipTest(unittest.TestCase):
    """ADA-041: shared-VRAM registry operations and backing import must stay on
    the owning bridge connection; a second control connection would fail closed."""

    def test_plugin_uses_bridge_shared_surface_connection(self):
        src = read("RedNaviMTL/compute.m")
        m = re.search(r"static BOOL rn_call_shared_surface\([^;]*\{.*?\n\}", src, re.S)
        self.assertIsNotNone(m, "rn_call_shared_surface not found")
        body = m.group(0)
        self.assertIn("rn_vk_shared_surface_call_v2", body)
        self.assertIn("backing_addr", body)
        self.assertIn("backing_bytes", body)
        self.assertNotIn("IOConnectCallStructMethod", body)
        self.assertNotIn("rn_shared_surface_token(", src)
        avail = re.search(r"static BOOL rn_shared_surface_available\([^;]*\{.*?\n\}", src, re.S)
        self.assertIsNotNone(avail)
        self.assertIn("RN_CAP_SHARED_SURFACE", avail.group(0))

    def test_mesa_bridge_exports_shared_surface_call(self):
        src = read("mesa-bridge/src/ac_apple_iokit.c")
        self.assertIn("rn_bridge_shared_surface", src)
        self.assertIn("rn_bridge_shared_surface_v2", src)
        self.assertIn("rn_bridge_caps", src)
        self.assertIn("RN_CAP_SHARED_SURFACE", src)
        self.assertIn("RN_UC_SHARED_SURFACE", src)
        patch = read("mesa-bridge/patches/0001-radv-darwin-iokit.patch")
        self.assertIn("+int rn_bridge_shared_surface", patch)
        self.assertIn("+int rn_bridge_shared_surface_v2", patch)
        self.assertIn("+int rn_bridge_caps", patch)

    def test_kernel_threads_owner_tag_through_registry_and_import(self):
        src = read("RedNavi/kern_probe.cpp")
        self.assertIn("handleSharedSurface(in, out, ownerTag)", src)
        self.assertIn("handleSharedSurfaceV2(in, proof, out, ownerTag, sharedGrants)", src)
        self.assertIn("importNavi33SharedSurfaceBo(surfId, plane, in.size, ownerTag)", src)
        self.assertIn("importNavi33SharedSurfaceGrant(", src)
        self.assertIn("sharedSurfaces.lookupBoForImport(iosurfaceId, plane, bytes, ownerTag)", src)
        self.assertIn("sharedSurfaces.lookupBoBySerial(", src)


class DiagnosticAndDeferredBoundariesTest(unittest.TestCase):
    """Verify retain/defer boundaries (ADA-011/021/040/042)."""

    def test_legacy_accel_not_referenced_by_desktop_boot(self):
        boot = read("scripts/rn_gpu_desktop_boot.sh")
        self.assertNotIn("RedNaviAccel\"", boot)
        self.assertNotIn("RedNaviAccel ", boot)
        self.assertIn("RedNaviAccel2", boot)

    def test_disabled_upstream_blit_is_removed(self):
        src = read("RedNaviMTL/compute.m")
        self.assertNotIn("upstream variant: region check", src)

    def test_plugin_log_label_has_no_policy_branch(self):
        src = read("RedNaviMTL/plugin.m")
        m = re.search(r"void rn_log\([^)]*\)\s*\{(.*?)\n\}", src, re.S)
        self.assertIsNotNone(m)
        self.assertNotRegex(m.group(1), r"(?:strcmp|strncmp|strcasecmp)\s*\(\s*(?:name|getprogname)")

    def test_plugin_file_logging_is_private_and_nonblocking(self):
        src = read("RedNaviMTL/plugin.m")
        log = re.search(r"void rn_log\([^)]*\)\s*\{(.*?)\n\}", src, re.S)
        opener = re.search(r"static int rn_open_log_file\([^)]*\)\s*\{(.*?)\n\}", src, re.S)
        self.assertIsNotNone(log)
        self.assertIsNotNone(opener)
        self.assertNotIn('access("/Users/Shared/rednavi-log"', log.group(1))
        self.assertNotIn("/private/var/tmp/rednavi-metal", src)
        self.assertIn('getenv("RN_METAL_COMPUTE")', log.group(1))
        self.assertIn('getenv("RN_LOG_FILE")', log.group(1))
        for flag in ("O_NOFOLLOW", "O_NONBLOCK", "O_CLOEXEC"):
            self.assertIn(flag, opener.group(1))
        self.assertIn("S_ISREG(st.st_mode)", opener.group(1))
        self.assertIn("st.st_uid != owner", opener.group(1))
        self.assertIn("fchmod(fd, S_IRUSR | S_IWUSR)", opener.group(1))


if __name__ == "__main__":
    unittest.main()
