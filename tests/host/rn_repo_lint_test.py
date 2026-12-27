# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Unit tests for tools/rn_repo_lint.py."""

import hashlib
import os
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, "tools"))

import rn_repo_lint


class RepoLintTest(unittest.TestCase):
    def _init_git(self, td):
        subprocess.run(["git", "init", "-q", td], check=True)
        subprocess.run(["git", "-C", td, "config", "user.email", "test@example.com"], check=True)
        subprocess.run(["git", "-C", td, "config", "user.name", "Test"], check=True)

    def test_rejects_forbidden_extensions_and_firmware_headers(self):
        self.assertTrue(rn_repo_lint.check_file_path_rules("RedNavi/psp_fw.h"))
        self.assertTrue(rn_repo_lint.check_file_path_rules("RedNavi/blob.bin"))
        self.assertTrue(rn_repo_lint.check_file_path_rules(".DS_Store"))
        self.assertTrue(rn_repo_lint.check_file_path_rules("docs/vbios.rom"))
        self.assertFalse(rn_repo_lint.check_file_path_rules("tests/compile/psp_fw.h"))
        self.assertFalse(rn_repo_lint.check_file_path_rules("RedNavi/rn_uapi.h"))

    def test_vcn_requires_both_a_pinned_manifest_and_exact_library(self):
        with tempfile.TemporaryDirectory() as td:
            prefix = rn_repo_lint.VCN_PREFIX
            os.makedirs(os.path.join(td, prefix))
            rel = prefix + "libvulkan_radeon.dylib"
            path = os.path.join(td, rel)
            manifest = os.path.join(td, rn_repo_lint.VCN_MANIFEST)

            def write_fixture(data):
                entry = hashlib.sha256(data).hexdigest() + "  libvulkan_radeon.dylib\n"
                with open(manifest, "wb") as fp:
                    fp.write(entry.encode())
                with open(path, "wb") as fp:
                    fp.write(data)
                return hashlib.sha256(entry.encode()).hexdigest()

            pin = write_fixture(b"\0original")
            with mock.patch.object(rn_repo_lint, "VCN_MANIFEST_SHA256", pin):
                self.assertFalse(rn_repo_lint.check_file_path_rules(rel, td))
                other = prefix + "other.dylib"
                os.rename(path, os.path.join(td, other))
                self.assertTrue(rn_repo_lint.check_file_path_rules(other, td))
                os.symlink("other.dylib", path)
                self.assertTrue(rn_repo_lint.check_file_path_rules(rel, td))
                os.unlink(path)
                with open(path, "wb") as fp:
                    fp.write(b"\0changed")
                self.assertTrue(rn_repo_lint.check_file_path_rules(rel, td))
                write_fixture(b"\0changed")
                self.assertTrue(rn_repo_lint.check_file_path_rules(rel, td))
                self.assertTrue(rn_repo_lint.check_file_contents(td, rn_repo_lint.VCN_MANIFEST))
                os.unlink(manifest)
                self.assertTrue(rn_repo_lint.check_file_path_rules(rel, td))
                self.assertTrue(rn_repo_lint.check_file_path_rules("RedNavi/libvulkan_radeon.dylib", td))

    def test_rejects_personal_paths_and_allows_shared(self):
        with tempfile.TemporaryDirectory() as td:
            bad = os.path.join(td, "bad.sh")
            with open(bad, "w", encoding="utf-8") as fp:
                fp.write("#!/bin/sh\nROOT=/Users/alice/RedNavi\n")
            errs = rn_repo_lint.check_file_contents(td, "bad.sh")
            self.assertTrue(any("personal machine path" in e for e in errs), errs)

            ok = os.path.join(td, "ok.sh")
            with open(ok, "w", encoding="utf-8") as fp:
                fp.write("#!/bin/sh\nLOG=/Users/Shared/rednavi.log\n")
            self.assertEqual([], rn_repo_lint.check_file_contents(td, "ok.sh"))

    def test_rejects_agent_tool_error_artifacts(self):
        with tempfile.TemporaryDirectory() as td:
            bad = os.path.join(td, "doc.md")
            with open(bad, "w", encoding="utf-8") as fp:
                fp.write("The requested file reference is not currently visible.\n")
            errs = rn_repo_lint.check_file_contents(td, "doc.md")
            self.assertTrue(any("agent session/tool artifact" in e for e in errs), errs)

    def test_rejects_prohibited_provenance_in_runtime_source(self):
        with tempfile.TemporaryDirectory() as td:
            bad = os.path.join(td, "bad.c")
            with open(bad, "w", encoding="utf-8") as fp:
                fp.write("int x = nvmtl_vk_init();\n")
            errs = rn_repo_lint.check_file_contents(td, "bad.c")
            self.assertTrue(any("prohibited provenance" in e for e in errs), errs)

    def test_checks_markdown_relative_links(self):
        with tempfile.TemporaryDirectory() as td:
            with open(os.path.join(td, "exists.md"), "w", encoding="utf-8") as fp:
                fp.write("# Exists\n")
            with open(os.path.join(td, "index.md"), "w", encoding="utf-8") as fp:
                fp.write("[good](exists.md) and [bad](missing.md#sec)\n")
            errs = rn_repo_lint.check_file_contents(td, "index.md")
            self.assertEqual(1, len(errs), errs)
            self.assertIn("missing.md#sec", errs[0])

    def test_diff_enforces_spdx_on_added_source_files(self):
        with tempfile.TemporaryDirectory() as td:
            self._init_git(td)
            with open(os.path.join(td, "base.c"), "w", encoding="utf-8") as fp:
                fp.write("// SPDX-License-Identifier: BSD-3-Clause\nint a = 1;\n")
            subprocess.run(["git", "-C", td, "add", "base.c"], check=True)
            subprocess.run(["git", "-C", td, "commit", "-q", "-m", "Base: add base.c"], check=True)
            base_sha = subprocess.check_output(["git", "-C", td, "rev-parse", "HEAD"], text=True).strip()

            with open(os.path.join(td, "no_spdx.c"), "w", encoding="utf-8") as fp:
                fp.write("int b = 2;\n")
            with open(os.path.join(td, "with_spdx.c"), "w", encoding="utf-8") as fp:
                fp.write("// SPDX-License-Identifier: BSD-3-Clause\nint c = 3;\n")
            subprocess.run(["git", "-C", td, "add", "no_spdx.c", "with_spdx.c"], check=True)
            subprocess.run(["git", "-C", td, "commit", "-q", "-m", "Base: add files"], check=True)

            errs, checked = rn_repo_lint.lint_diff("%s...HEAD" % base_sha, root=td)
            self.assertEqual(2, checked)
            self.assertEqual(1, len(errs), errs)
            self.assertIn("no_spdx.c", errs[0])
            self.assertIn("SPDX-License-Identifier", errs[0])

    def test_rejects_verbatim_duplicate_test_blocks(self):
        block = "\n".join(
            f"    assert(check_contract_case(ctx, {i}, 0x12345678u + {i}) == 0);"
            for i in range(14)
        )
        with tempfile.TemporaryDirectory() as td:
            os.makedirs(os.path.join(td, "tests", "host"))
            p = os.path.join(td, "tests", "host", "dup_test.c")
            with open(p, "w", encoding="utf-8") as fp:
                fp.write("int main(void) {\n" + block + "\n    // pasted twice\n" + block + "\n}\n")
            errs = rn_repo_lint.check_file_contents(td, "tests/host/dup_test.c")
            self.assertTrue(any("duplicate test block" in e for e in errs), errs)


if __name__ == "__main__":
    unittest.main()
