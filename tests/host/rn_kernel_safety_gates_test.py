# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Static contract checks for kernel safety gates, stack/symbol checks, and Navi 33 parity.

Replaces prose guardrails previously duplicated in AGENTS.md, CONTRIBUTING.md,
NAVI33_HARDCODING_AUDIT.md, and mesa-bridge/README.md.
"""

import os
import re
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def read(rel):
    with open(os.path.join(ROOT, rel), encoding="utf-8", errors="replace") as fp:
        return fp.read()


class KernelSafetyGatesTest(unittest.TestCase):
    def test_gpu_writing_boot_args_stay_opt_in_fail_closed(self):
        src = read("RedNavi/kern_probe.cpp")
        required_opt_in = (
            "rednavi_psp_load",
            "rednavi_psp_ring",
            "rednavi_psp_cmd",
            "rednavi_psp_tmr",
            "rednavi_psp_toc",
            "rednavi_smu_load",
            "rednavi_gc_load",
            "rednavi_dp_init",
            "rednavi_dp_train",
            "rednavi_dcn_replay",
            "rednavi_dcn_dump_unsafe",
            "rednavi_fb",
            "rednavi_navi33_fb",
            "rednavi_navi33_modeset",
            "rednavi_navi33_live_scanout",
            "rednavi_navi33_irq",
            "rednavi_navi33_sdma",
            "rednavi_uc_anyone",
        )
        for arg in required_opt_in:
            # Verify each stage checks PE_parse_boot_argn("arg", ...) with a fail-closed
            # guard (!PE_parse_boot_argn(...) or PE_parse_boot_argn(...) && ...).
            pat = re.compile(r'PE_parse_boot_argn\(\s*"%s"' % re.escape(arg))
            m = pat.search(src)
            self.assertIsNotNone(m, "missing opt-in boot-arg gate for %s" % arg)
            line_start = src.rfind("\n", 0, m.start()) + 1
            line_end = src.find("\n", m.end())
            line = src[line_start:line_end]
            self.assertTrue(
                ("!" in line[: m.start() - line_start])
                or ("&&" in line)
                or ("= 0" in line),
                "boot-arg %s must default fail-closed: %s" % (arg, line.strip()),
            )

    def test_makefile_enforces_kernel_stack_and_unresolved_symbols(self):
        mk = read("Makefile")
        # XNU x86_64 kernel stacks are 16 KiB; keep single-frame cap <= 2048 B so deep
        # IOLog/os_log/kqueue wakeup paths cannot double-fault into the guard page.
        self.assertIn("-Wframe-larger-than=2048 -Werror=frame-larger-than", mk)
        limits = [int(v) for v in re.findall(r"-Wframe-larger-than=(\d+)", mk)]
        self.assertTrue(limits and all(v <= 2048 for v in limits),
                        "kernel stack frame cap must stay <= 2048 B: %r" % (limits,))
        for binary in (
            "$(KEXT)/Contents/MacOS/RedNavi",
            "$(FBKEXT)/Contents/MacOS/RedNaviFB",
            "$(ACCELKEXT)/Contents/MacOS/RedNaviAccel",
            "$(ACCEL2KEXT)/Contents/MacOS/RedNaviAccel2",
            "$(DIAGKEXT)/Contents/MacOS/RedNaviNavi33Diag",
            "$(P4KEXT)/Contents/MacOS/RedNaviNavi33P4",
        ):
            self.assertIn("nm -u %s" % binary, mk, "missing nm -u unresolved-symbol check for %s" % binary)

    def test_host_tests_never_compile_with_ndebug(self):
        # Host tests rely on assert() checks; -DNDEBUG would silently drop assertions.
        mk = read("Makefile")
        m = re.search(r"(?m)^test:.*?(?=\n[a-zA-Z0-9_.-]+:|\Z)", mk, re.S)
        self.assertIsNotNone(m, "Makefile test: target not found")
        self.assertNotIn("-DNDEBUG", m.group(0), "host test target must never pass -DNDEBUG")
        self.assertNotIn("-DNDEBUG", read("mesa-bridge/Makefile"), "mesa-bridge tests must never pass -DNDEBUG")


class Navi33AntiHardcodingTest(unittest.TestCase):
    def test_navi33_dev_info_not_navi32(self):
        hdr = read("RedNavi/navi33_dev_info.h")
        self.assertIn("d.device_id = 0x7480;", hdr)
        self.assertIn("d.external_rev = 0x10;", hdr)
        self.assertIn("d.cu_active_number = 32;", hdr)
        self.assertIn("kIpDiscoveryVersion = 0x000b0002", hdr)
        self.assertIn("0x343", hdr)
        self.assertNotIn("d.device_id = 0x747e", hdr)
        self.assertNotIn("d.cu_active_number = 60", hdr)

    def test_bridge_enforces_lower_half_va_and_dynamic_card_identity(self):
        bridge = read("mesa-bridge/src/ac_apple_iokit.c")
        self.assertIn("dev->dev_info.high_va_offset = 0;", bridge)
        self.assertIn("dev->dev_info.high_va_max = 0;", bridge)
        self.assertIn("pcidebug", bridge)
        self.assertIn("0x7480", bridge)

    def test_plists_match_navi33_pci_id(self):
        self.assertIn("0x74801002", read("RedNaviP4/Info.plist.in"))
        accel2 = read("RedNaviAccel2/Info.plist.in")
        self.assertIn("0x74801002", accel2)
        self.assertIn("0x747e1002", accel2)


if __name__ == "__main__":
    unittest.main()
