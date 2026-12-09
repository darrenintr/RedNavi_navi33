# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Host-only unit tests for desktop Metal admission parity and audit tooling."""
import importlib.util
import json
import os
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "rn_desktop_admission_audit.py"
SPEC = importlib.util.spec_from_file_location("rn_desktop_admission_audit", SCRIPT)
assert SPEC and SPEC.loader
audit = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(audit)


class DesktopAdmissionAuditTest(unittest.TestCase):
    def test_repository_allowlist_fallback_and_registry_parity(self):
        result = audit.check_parity()
        self.assertTrue(result["ok"], result["problems"])
        self.assertEqual(result["allowlist_count"], result["fallback_count"])
        self.assertEqual(result["allowlist_count"], result["registry_count"])
        self.assertEqual(result["tier1_missing"], [])
        self.assertEqual(len(result["tier1_present"]), len(audit.TIER1_DESKTOP_UI_PROCESSES))

    def test_parity_detects_drift_between_allowlist_and_fallback(self):
        with tempfile.TemporaryDirectory() as tmp:
            allow = os.path.join(tmp, "allowlist.txt")
            comp = os.path.join(tmp, "compute.m")
            reg = os.path.join(tmp, "process_identity.json")
            Path(allow).write_text("WindowServer\nFinder\n", encoding="utf-8")
            Path(comp).write_text('static const char *const allowed[] = {\n    "WindowServer",\n};\n', encoding="utf-8")
            Path(reg).write_text(json.dumps({"exceptions": [{"id": "PI-014", "processes": ["WindowServer"]}]}), encoding="utf-8")
            res = audit.check_parity(allow, comp, reg)
            self.assertFalse(res["ok"])
            self.assertTrue(any("allowlist.txt only" in p for p in res["problems"]))

    def test_parity_rejects_safety_excluded_process(self):
        with tempfile.TemporaryDirectory() as tmp:
            allow = os.path.join(tmp, "allowlist.txt")
            comp = os.path.join(tmp, "compute.m")
            reg = os.path.join(tmp, "process_identity.json")
            Path(allow).write_text("WindowServer\nloginwindow\n", encoding="utf-8")
            Path(comp).write_text('static const char *const allowed[] = {\n    "WindowServer",\n    "loginwindow",\n};\n', encoding="utf-8")
            Path(reg).write_text(json.dumps({"exceptions": [{"id": "PI-014", "processes": ["WindowServer", "loginwindow"]}]}), encoding="utf-8")
            res = audit.check_parity(allow, comp, reg)
            self.assertFalse(res["ok"])
            self.assertTrue(any("safety-excluded" in p for p in res["problems"]))

    def test_allowlist_parser_rejects_bare_negation_and_overlong_lines(self):
        with tempfile.TemporaryDirectory() as tmp:
            bad = os.path.join(tmp, "allowlist.txt")
            Path(bad).write_text("WindowServer\n!\n" + ("x" * 130) + "\n", encoding="utf-8")
            _entries, _negs, errs = audit.parse_allowlist_file(bad)
            self.assertTrue(any("bare '!'" in e for e in errs))
            self.assertTrue(any("line cap" in e for e in errs))

    def test_parse_air_batch_output_extracts_counts_and_buckets(self):
        sample = (
            "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib: 80 functions (24 vertex, 37 fragment, 0 kernel)\n"
            "tried 61: validated 24 vertex, 31 fragment, 0 kernel; 0 failed external SPIR-V validation\n"
            "      1 x primitive_custom_fragment: needs pipeline input: LinkedFunction { symbol: \"custom_fn\" }\n"
            "         e.g. primitive_custom_fragment: ...\n"
            "      1 x uber_resolve_fragment: graphics stage needs push constants\n"
        )
        parsed = audit.parse_air_batch_output(sample)
        self.assertEqual(parsed["tried"], 61)
        self.assertEqual(parsed["validated_vertex"], 24)
        self.assertEqual(parsed["validated_fragment"], 31)
        self.assertEqual(parsed["validated_kernel"], 0)
        self.assertEqual(parsed["validated_total"], 55)
        self.assertEqual(parsed["invalid_spirv"], 0)
        self.assertEqual(len(parsed["buckets"]), 2)

    def test_checklist_includes_per_process_and_global_rollback(self):
        text = audit.format_rollout_checklist()
        self.assertIn("/Users/Shared/rednavi-deny", text)
        self.assertIn("/Users/Shared/rednavi-on", text)
        self.assertIn("/Users/Shared/rednavi-off", text)
        self.assertIn("rednavi_mtl_gate=2", text)
        self.assertIn('log stream --level debug', text)
        self.assertIn('subsystem == "org.rednavi.metal"', text)
        self.assertNotIn("/private/var/tmp/rednavi-metal", text)


if __name__ == "__main__":
    unittest.main()
