# SPDX-License-Identifier: BSD-3-Clause
"""Unit tests for tools/rn_upstream_intake.py."""

import copy
import json
import os
import sys
import tempfile
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import rn_upstream_intake  # noqa: E402

LEDGER = os.path.join(ROOT, "docs", "architecture", "upstream-intake.json")
CATALOGUE = os.path.join(ROOT, "tests", "catalogue", "catalogue.json")


def write_ledger(data):
    fd, path = tempfile.mkstemp(suffix=".json")
    with os.fdopen(fd, "w") as f:
        json.dump(data, f)
    return path


class UpstreamIntakeTest(unittest.TestCase):
    def setUp(self):
        with open(LEDGER) as f:
            self.base = json.load(f)
        self.tmp = None

    def tearDown(self):
        if self.tmp and os.path.exists(self.tmp):
            os.unlink(self.tmp)

    def errors(self, data):
        self.tmp = write_ledger(data)
        return rn_upstream_intake.validate(self.tmp, CATALOGUE)

    def test_shipped_ledger_is_valid(self):
        self.assertEqual([], rn_upstream_intake.validate(LEDGER, CATALOGUE))

    def test_missing_scalar_field_is_rejected(self):
        data = copy.deepcopy(self.base)
        del data["entries"][0]["owner"]
        self.assertTrue(any("owner" in e for e in self.errors(data)))

    def test_unpinned_entry_without_pin_gap_is_rejected(self):
        data = copy.deepcopy(self.base)
        data["entries"][0]["version"]["status"] = "unpinned-legacy"
        data["entries"][0].pop("pin_gap", None)
        self.assertTrue(any("pin_gap" in e for e in self.errors(data)))

    def test_pinned_entry_needs_no_pin_gap(self):
        data = copy.deepcopy(self.base)
        for e in data["entries"]:
            if e["version"]["status"] == "pinned":
                e.pop("pin_gap", None)
        self.assertEqual([], self.errors(data))

    def test_evidence_level_is_required(self):
        data = copy.deepcopy(self.base)
        data["entries"][0]["evidence"] = "we tested it"
        self.assertTrue(any("evidence" in e for e in self.errors(data)))

    def test_local_path_must_exist(self):
        data = copy.deepcopy(self.base)
        data["entries"][0]["local_paths"] = ["no/such/file.c"]
        self.assertTrue(any("no/such/file.c" in e for e in self.errors(data)))

    def test_test_id_must_be_a_catalogue_case(self):
        data = copy.deepcopy(self.base)
        data["entries"][0]["tests"] = ["host.no_such_case"]
        self.assertTrue(any("catalogue" in e for e in self.errors(data)))

    def test_duplicate_and_unsorted_ids_are_rejected(self):
        data = copy.deepcopy(self.base)
        data["entries"][1]["id"] = data["entries"][0]["id"]
        errs = self.errors(data)
        self.assertTrue(any("duplicate" in e for e in errs))

    def test_unsorted_ids_are_rejected(self):
        data = copy.deepcopy(self.base)
        data["entries"][0], data["entries"][1] = data["entries"][1], data["entries"][0]
        self.assertTrue(any("sorted" in e for e in self.errors(data)))


if __name__ == "__main__":
    unittest.main()
