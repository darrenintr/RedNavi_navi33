"""Host-only tests for the process-identity review gate."""
import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools" / "rn_identity_review.py"
SPEC = importlib.util.spec_from_file_location("rn_identity_review", SCRIPT)
assert SPEC and SPEC.loader
review = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(review)


def registry_file(entries):
    tmp = tempfile.NamedTemporaryFile("w", suffix=".json", delete=False)
    json.dump({"schema": 1, "exceptions": entries}, tmp)
    tmp.close()
    return tmp.name


def entry(pattern, **extra):
    data = {
        "id": "T-001",
        "path": "RedNaviMTL/compute.m",
        "pattern": pattern,
        "processes": ["Newshost"],
        "decision": "temporary-exception",
        "classification": "test",
        "correctness_impact": True,
        "owner": "test",
        "rationale": "fixture",
        "tests": [],
        "evidence": "E0; fixture",
        "removal_criterion": "fixture removal",
    }
    data.update(extra)
    return data


class IdentityReviewTest(unittest.TestCase):
    def test_current_tree_has_no_unregistered_or_stale_identity_branch(self):
        entries = review.load_registry(review.DEFAULT_REGISTRY)
        missing, matched = review.report_unregistered(review.scan_all(), entries)
        stale = [e.get("id") for e, _ in entries
                 if e.get("match_expected", True) and e.get("id") not in matched]
        self.assertEqual(missing, [])
        self.assertEqual(stale, [])

    def test_diff_flags_new_process_branch(self):
        diff = """diff --git a/RedNaviMTL/compute.m b/RedNaviMTL/compute.m
--- a/RedNaviMTL/compute.m
+++ b/RedNaviMTL/compute.m
@@ -10,2 +10,3 @@
 context
+        if (!strcmp(getprogname(), \"Newshost\")) enabled = YES;
"""
        found = review.scan_diff_text(diff)
        self.assertEqual(len(found), 1)
        self.assertEqual(found[0].process, "Newshost")
        self.assertEqual(found[0].line_number, 11)

    def test_registered_exception_permits_diff_line(self):
        diff = """diff --git a/RedNaviMTL/compute.m b/RedNaviMTL/compute.m
--- a/RedNaviMTL/compute.m
+++ b/RedNaviMTL/compute.m
@@ -10,2 +10,3 @@
 context
+        if (!strcmp(getprogname(), \"Newshost\")) enabled = YES;
"""
        path = registry_file([entry(r"strcmp\(getprogname\(\), \"Newshost\"\)")])
        entries = review.load_registry(path)
        missing, _ = review.report_unregistered(review.scan_diff_text(diff), entries)
        self.assertEqual(missing, [])

    def test_diff_uses_context_for_normalized_process_name(self):
        diff = """diff --git a/RedNaviMTL/compute.m b/RedNaviMTL/compute.m
--- a/RedNaviMTL/compute.m
+++ b/RedNaviMTL/compute.m
@@ -20,3 +20,4 @@
         char name[128];
         strlcpy(name, getprogname(), sizeof(name));
+        if (!strncmp(name, \"SimMetalHost (\", 14)) normalize(name);
"""
        found = review.scan_diff_text(diff)
        self.assertEqual(len(found), 1)
        self.assertEqual(found[0].process, "SimMetalHost (")

    def test_comments_and_nonprocess_service_names_are_not_flagged(self):
        diff = """diff --git a/RedNaviMTL/compute.m b/RedNaviMTL/compute.m
--- a/RedNaviMTL/compute.m
+++ b/RedNaviMTL/compute.m
@@ -1,2 +1,4 @@
 context
+// if (!strcmp(getprogname(), \"Newshost\")) enabled = YES;
+        if (!strcmp(name, \"AMDSupport\")) found = s;
"""
        self.assertEqual(review.scan_diff_text(diff), [])

    def test_registry_requires_review_metadata(self):
        bad = entry(r"Newshost")
        del bad["tests"]
        path = registry_file([bad])
        with self.assertRaisesRegex(ValueError, "missing tests"):
            review.load_registry(path)

    def test_registry_requires_removal_or_long_term_rationale(self):
        bad = entry(r"Newshost")
        del bad["removal_criterion"]
        path = registry_file([bad])
        with self.assertRaisesRegex(ValueError, "removal_criterion"):
            review.load_registry(path)


if __name__ == "__main__":
    unittest.main()
