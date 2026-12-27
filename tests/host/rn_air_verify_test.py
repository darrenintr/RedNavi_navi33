# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Unit tests for tools/rn_air_verify.py."""

import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import rn_air_verify


class AirVerifyTest(unittest.TestCase):
    def test_accepts_valid_otool_output(self):
        sample = (
            "librn_air2spirv.dylib:\n"
            "\t@rpath/librn_air2spirv.dylib (compatibility version 0.0.0, current version 0.0.0)\n"
            "\t/usr/lib/libiconv.2.dylib (compatibility version 7.0.0, current version 7.0.0)\n"
            "\t/usr/lib/libSystem.B.dylib (compatibility version 1.0.0, current version 1351.0.0)\n"
        )
        self.assertEqual([], rn_air_verify.verify_otool_output(sample))

    def test_rejects_build_path_install_name(self):
        fake_home = "/Users/" + "alice"
        sample = (
            "librn_air2spirv.dylib:\n"
            "\t%s/rn-air2spirv/target/release/deps/librn_air2spirv.dylib (compatibility version 0.0.0)\n"
            "\t/usr/lib/libSystem.B.dylib\n" % fake_home
        )
        errs = rn_air_verify.verify_otool_output(sample)
        self.assertGreaterEqual(len(errs), 2, errs)
        self.assertTrue(any("@rpath/librn_air2spirv.dylib" in e for e in errs), errs)
        self.assertTrue(any("personal path" in e for e in errs), errs)

    def test_checks_required_nm_exports(self):
        nm_ok = "\n".join("0000000000001000 T _%s" % s for s in rn_air_verify.REQUIRED_EXPORTS)
        self.assertEqual([], rn_air_verify.verify_nm_output(nm_ok))

        nm_missing = "0000000000001000 T _rn_air_abi_version\n"
        errs = rn_air_verify.verify_nm_output(nm_missing)
        self.assertEqual(1, len(errs), errs)
        self.assertIn("rn_air_abi_layout_v1", errs[0])

    def test_checks_abi_v4_exports(self):
        all_syms = rn_air_verify.REQUIRED_EXPORTS + rn_air_verify.ABI_V4_EXPORTS
        nm_ok = "\n".join("0000000000001000 T _%s" % s for s in all_syms)
        self.assertEqual([], rn_air_verify.verify_nm_output(nm_ok, required=all_syms))

        nm_v3 = "\n".join("0000000000001000 T _%s" % s for s in rn_air_verify.REQUIRED_EXPORTS)
        errs = rn_air_verify.verify_nm_output(nm_v3, required=all_syms)
        self.assertEqual(1, len(errs), errs)
        self.assertIn("rn_air_identity_constants_v1", errs[0])

    def test_extracts_makefile_hashes(self):
        with open(os.path.join(ROOT, "Makefile"), encoding="utf-8", errors="replace") as fp:
            pins = rn_air_verify.extract_makefile_hashes(fp.read())
        self.assertTrue(pins, "expected pinned RN_AIR_*_HASH entries in Makefile")


if __name__ == "__main__":
    unittest.main()
