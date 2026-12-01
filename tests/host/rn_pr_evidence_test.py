# SPDX-License-Identifier: BSD-3-Clause
"""Test the PR metadata gate against descriptions and GitHub event payloads."""

import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from rn_pr_evidence import validate


def description(level="E1", lane="host"):
    return f"""## Summary

Review an evidence report.

## Evidence

- Level: {level}
- Lane: {lane}
- Revision: `abcdef123456`
- Tests: `make test`
- Results: 131 cases passed
- Gaps: Hardware paths were outside the test scope

## Test plan
"""


class PullRequestEvidenceTest(unittest.TestCase):
    def test_each_level_accepts_its_lane(self):
        for level, lane in (("E0", "source-review"), ("E1", "host"), ("E1", "metal-host"),
                            ("E2", "software-vulkan"), ("E3", "hardware-offscreen"),
                            ("E4", "hardware-integration")):
            with self.subTest(level=level, lane=lane):
                body = description(level, lane)
                if level in ("E3", "E4"):
                    body = body.replace("## Test plan", "- Bench: RX 7600 on macOS\n"
                                        f"- Artifact SHA-256: {'a1' * 32}\n\n## Test plan")
                self.assertEqual(validate(body), [])

    def test_unfilled_template_lists_required_fields(self):
        body = (ROOT / ".github/pull_request_template.md").read_text(encoding="utf-8")
        self.assertEqual(validate(body), [f"Evidence field {field} is required" for field in
                                         ("Level", "Lane", "Revision", "Tests", "Results", "Gaps")])

    def test_comments_fenced_examples_and_other_sections_do_not_count(self):
        body = description().replace("- Results: 131 cases passed",
            "<!-- - Results: pass -->\n~~~markdown\n- Results: pass\n~~~")
        body += "- Results: pass"
        self.assertEqual(validate(body), ["Evidence field Results is required"])
        self.assertEqual(validate("```markdown\n" + description() + "```"),
                         ["Provide exactly one '## Evidence' section"])
        self.assertEqual(validate("```html\n<!--\n```\n\n" + description()), [])

    def test_duplicate_sections_or_fields_are_rejected(self):
        self.assertEqual(validate(description() * 2), ["Provide exactly one '## Evidence' section"])
        body = description().replace("- Level: E1", "- Level: E1\n- Level: E1")
        self.assertEqual(validate(body), ["Evidence field Level must appear once"])

    def test_invalid_level_lane_and_revision(self):
        self.assertIn("Evidence level must be E0, E1, E2, E3 or E4",
                      validate(description("E5")))
        self.assertEqual(validate(description("E2", "host")),
                         ["E2 evidence requires lane software-vulkan"])
        self.assertIn("Evidence Revision must be a Git commit hash (7 to 40 hex digits)",
                      validate(description().replace("abcdef123456", "main")))

    def test_hardware_requires_machine_and_matching_artifact_digest_shape(self):
        body = description("E4", "hardware-integration")
        self.assertEqual(validate(body), ["Evidence field Bench is required",
                                          "Evidence field Artifact SHA-256 is required"])
        body = body.replace("## Test plan", "- Bench: RX 7600\n- Artifact SHA-256: unknown")
        self.assertEqual(validate(body), ["Evidence Artifact SHA-256 must be a 64-digit hex digest"])

    def test_cli_reads_event_body_as_text(self):
        with TemporaryDirectory() as work:
            event_path = Path(work) / "event.json"
            command = [sys.executable, str(ROOT / "tools/rn_pr_evidence.py"), "--event", str(event_path)]
            for body, code in ((description(), 0), (None, 1), ({"unexpected": "JSON"}, 1)):
                with self.subTest(code=code, body_type=type(body)):
                    event_path.write_text(json.dumps({"pull_request": {"body": body}}), encoding="utf-8")
                    self.assertEqual(subprocess.run(command, capture_output=True).returncode, code)


if __name__ == "__main__":
    unittest.main()
