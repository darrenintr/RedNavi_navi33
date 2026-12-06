# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Unit tests for tools/rn_commit_lint.py."""

import os
import sys
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import rn_commit_lint


class CommitLintTest(unittest.TestCase):
    def test_accepts_area_subject_with_dco(self):
        msg = (
            "RedNaviFB: keep every vertical blank registration\n\n"
            "Tested on host lane.\n\n"
            "Signed-off-by: Jane Doe <jane@example.com>\n"
        )
        self.assertEqual([], rn_commit_lint.validate_message(msg))

    def test_rejects_conventional_commit_prefixes(self):
        for bad in (
            "feat: add thing\n\nSigned-off-by: A <a@b.c>\n",
            "fix(RedNaviMTL): avoid crash\n\nSigned-off-by: A <a@b.c>\n",
            "chore!: drop old doc\n\nSigned-off-by: A <a@b.c>\n",
        ):
            errs = rn_commit_lint.validate_message(bad)
            self.assertTrue(any("Conventional Commit" in e for e in errs), errs)

    def test_rejects_missing_signed_off_by(self):
        msg = "RedNavi: add stack check\n"
        errs = rn_commit_lint.validate_message(msg)
        self.assertTrue(any("Signed-off-by" in e for e in errs), errs)

    def test_rejects_non_english_cjk_text(self):
        msg = "RedNavi: 修复问题\n\nSigned-off-by: A <a@b.c>\n"
        errs = rn_commit_lint.validate_message(msg)
        self.assertTrue(any("English" in e for e in errs), errs)

    def test_rejects_empty_message(self):
        self.assertTrue(rn_commit_lint.validate_message("# comment only\n"))


if __name__ == "__main__":
    unittest.main()
