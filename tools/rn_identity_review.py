#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Review gate for branches selected by process identity.

The scanner deliberately looks for control-flow uses of process identity, not for
mere mentions of a process in a comment or log string.  A detection is accepted
only when tests/policy/process_identity.json contains an exception whose path and
line pattern match it.  The registry entry carries the review metadata: owner,
classification, tests, evidence and the condition for removing the exception.

Modes:
  --all           scan the runtime source tree (used by the host lane)
  --diff A...B    scan lines added by a git diff (used by pull-request CI)
"""

import argparse
import json
import os
import re
import subprocess
import sys
from dataclasses import dataclass

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_REGISTRY = os.path.join(ROOT, "tests", "policy", "process_identity.json")

SOURCE_ROOTS = (
    "RedNavi",
    "RedNaviAccel",
    "RedNaviAccel2",
    "RedNaviDiag",
    "RedNaviFB",
    "RedNaviMTL",
    "RedNaviP4",
    "RedNaviVideo",
    "mesa-bridge",
    "scripts",
)
SOURCE_EXTS = {".c", ".cc", ".cpp", ".h", ".hpp", ".m", ".mm", ".py", ".sh"}
COMPARE_RE = re.compile(r"\b(?:strcmp|strncmp|strcasecmp|strncasecmp)\s*\(")
PROG_VAR_RE = re.compile(r"(?<![\w.>])(?:prog|process)(?!\w)")
NAME_VAR_RE = re.compile(r"(?<![\w.>])name(?!\w)")
CONTROL_RE = re.compile(r"\b(?:if|return|while|for)\b")
STRING_RE = re.compile(r'"([^"\\]*(?:\\.[^"\\]*)*)"')
HUNK_RE = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,\d+)? @@")


@dataclass(frozen=True)
class Detection:
    path: str
    line_number: int
    line: str
    kind: str
    process: str


def is_source_path(path):
    if not path or path.startswith(("build/", "docs/", "tests/")):
        return False
    first = path.split("/", 1)[0]
    return first in SOURCE_ROOTS and os.path.splitext(path)[1] in SOURCE_EXTS


def strip_comments(line, in_block):
    """Strip // and /* */ comments sufficiently for control-flow scanning."""
    out = []
    i = 0
    while i < len(line):
        if in_block:
            end = line.find("*/", i)
            if end < 0:
                return "".join(out), True
            i = end + 2
            in_block = False
            continue
        block = line.find("/*", i)
        slash = line.find("//", i)
        if slash >= 0 and (block < 0 or slash < block):
            out.append(line[i:slash])
            break
        if block < 0:
            out.append(line[i:])
            break
        out.append(line[i:block])
        i = block + 2
        in_block = True
    return "".join(out), in_block


def first_string(line):
    match = STRING_RE.search(line)
    return match.group(1) if match else ""


def detect_line(line, *, name_from_process=False):
    """Return a detection kind for a process-identity control-flow line."""
    s = line.strip()
    if not s or s.startswith(("#", "*", "//")):
        return None
    if COMPARE_RE.search(s):
        direct = "getprogname" in s
        process_variable = bool(PROG_VAR_RE.search(s))
        name_variable = bool(NAME_VAR_RE.search(s)) and name_from_process
        if direct or process_variable or name_variable:
            return "process-comparison"
    if "getprogname" in s and STRING_RE.search(s) and (CONTROL_RE.search(s) or COMPARE_RE.search(s)):
        return "process-api-control"
    if "processName" in s and STRING_RE.search(s) and (CONTROL_RE.search(s) or COMPARE_RE.search(s)):
        return "process-api-control"
    return None


def detection(path, line_number, line, kind):
    return Detection(path, line_number, " ".join(line.strip().split()), kind, first_string(line))


def scan_file(path):
    rel = os.path.relpath(path, ROOT)
    detections = []
    recent = []
    in_block = False
    with open(path, encoding="utf-8", errors="ignore") as f:
        for number, raw in enumerate(f, 1):
            code, in_block = strip_comments(raw.rstrip("\n"), in_block)
            name_context = any("getprogname" in line for line in recent[-12:])
            kind = detect_line(code, name_from_process=name_context)
            if kind:
                detections.append(detection(rel, number, code, kind))
            if code.strip():
                recent.append(code)
    return detections


def source_files():
    for top in SOURCE_ROOTS:
        base = os.path.join(ROOT, top)
        if not os.path.isdir(base):
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in {"build", ".git", "__pycache__"}]
            for filename in filenames:
                path = os.path.join(dirpath, filename)
                rel = os.path.relpath(path, ROOT)
                if is_source_path(rel):
                    yield path


def scan_all():
    detections = []
    for path in source_files():
        detections.extend(scan_file(path))
    return detections


def scan_diff_text(text):
    """Scan added lines in a unified diff, carrying context for name inference."""
    detections = []
    path = None
    new_line = 0
    recent_by_file = {}
    block_by_file = {}
    for raw in text.splitlines():
        if raw.startswith("+++ b/"):
            path = raw[6:]
            recent_by_file.setdefault(path, [])
            continue
        if raw.startswith("+++"):
            path = None
            continue
        hunk = HUNK_RE.match(raw)
        if hunk:
            new_line = int(hunk.group(1)) - 1
            continue
        if not path or not raw:
            continue
        if raw.startswith("-"):
            continue
        if raw.startswith(" ") or raw.startswith("+"):
            new_line += 1
            content = raw[1:]
            recent = recent_by_file.setdefault(path, [])
            code, block_by_file[path] = strip_comments(content, block_by_file.get(path, False))
            name_context = any("getprogname" in line for line in recent[-12:])
            if raw.startswith("+") and is_source_path(path):
                kind = detect_line(code, name_from_process=name_context)
                if kind:
                    detections.append(detection(path, new_line, code, kind))
            if code.strip():
                recent.append(code)
                del recent[:-24]
    return detections


def git_diff(revision):
    command = ["git", "-C", ROOT, "diff", "--no-ext-diff", "--unified=3", revision, "--"]
    result = subprocess.run(command, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or "git diff failed")
    return result.stdout


def load_registry(path):
    with open(path, encoding="utf-8") as f:
        data = json.load(f)
    entries = data.get("exceptions")
    if not isinstance(entries, list):
        raise ValueError("registry has no exceptions list")
    errors = []
    compiled = []
    required = {
        "path", "pattern", "processes", "decision", "classification",
        "correctness_impact", "owner", "rationale", "tests", "evidence",
    }
    seen_ids = set()
    for index, entry in enumerate(entries):
        label = entry.get("id", "entry %d" % (index + 1)) if isinstance(entry, dict) else "entry %d" % (index + 1)
        if isinstance(entry, dict) and entry.get("id") in seen_ids:
            errors.append("%s: duplicate id" % label)
        if isinstance(entry, dict) and entry.get("id"):
            seen_ids.add(entry.get("id"))
        if not isinstance(entry, dict):
            errors.append("%s: not an object" % label)
            continue
        missing = sorted(required - set(entry))
        if missing:
            errors.append("%s: missing %s" % (label, ", ".join(missing)))
        try:
            pattern = re.compile(entry.get("pattern", ""))
        except re.error as exc:
            errors.append("%s: invalid pattern: %s" % (label, exc))
            pattern = re.compile(r"(?!x)x")
        if entry.get("decision") not in {"temporary-exception", "long-term-exception", "rejected"}:
            errors.append("%s: decision must be temporary-exception, long-term-exception or rejected" % label)
        if not isinstance(entry.get("processes"), list) or not entry.get("processes") or not all(isinstance(x, str) and x for x in entry.get("processes", [])):
            errors.append("%s: processes must be a non-empty list of names" % label)
        if not isinstance(entry.get("correctness_impact"), bool):
            errors.append("%s: correctness_impact must be boolean" % label)
        if not isinstance(entry.get("tests"), list) or not all(isinstance(x, str) for x in entry.get("tests", [])):
            errors.append("%s: tests must be a list of case names (empty means an explicit coverage gap)" % label)
        if not isinstance(entry.get("match_expected", True), bool):
            errors.append("%s: match_expected must be boolean" % label)
        for field in ("owner", "rationale", "classification"):
            if not isinstance(entry.get(field), str) or not entry.get(field):
                errors.append("%s: %s must be nonempty" % (label, field))
        if not is_source_path(str(entry.get("path", ""))):
            errors.append("%s: path is outside the scanned runtime source roots" % label)
        if not re.match(r"^E[0-4](?:\b|;|,|\s)", str(entry.get("evidence", ""))):
            errors.append("%s: evidence must start with an E0-E4 level" % label)
        if not entry.get("removal_criterion") and not entry.get("long_term_rationale"):
            errors.append("%s: needs removal_criterion or long_term_rationale" % label)
        compiled.append((entry, pattern))
    if errors:
        raise ValueError("\n".join(errors))
    return compiled


def match_exception(det, entries):
    for entry, pattern in entries:
        if entry.get("path") == det.path and pattern.search(det.line):
            return entry
    return None


def report_unregistered(detections, entries):
    missing = []
    matched_ids = set()
    for det in detections:
        entry = match_exception(det, entries)
        if entry:
            matched_ids.add(entry.get("id"))
        else:
            missing.append(det)
    return missing, matched_ids


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--all", action="store_true", help="scan the runtime source tree")
    mode.add_argument("--diff", metavar="A...B", help="scan lines added by git diff A...B")
    parser.add_argument("--registry", default=DEFAULT_REGISTRY)
    parser.add_argument("--allow-stale", action="store_true", help="do not fail registry entries that match nothing in --all mode")
    args = parser.parse_args(argv)

    try:
        entries = load_registry(args.registry)
        detections = scan_all() if args.all else scan_diff_text(git_diff(args.diff))
    except (OSError, ValueError, RuntimeError) as exc:
        print("identity review: %s" % exc, file=sys.stderr)
        return 2

    missing, matched_ids = report_unregistered(detections, entries)
    for det in missing:
        print("unregistered process-identity branch: %s:%d: %s" % (det.path, det.line_number, det.line))
    stale = []
    if args.all and not args.allow_stale:
        for entry, _pattern in entries:
            if entry.get("match_expected", True) and entry.get("id") not in matched_ids:
                stale.append(entry.get("id", entry.get("path", "entry")))
    for entry_id in stale:
        print("stale process-identity exception: %s" % entry_id)
    if missing or stale:
        print("identity review: %d unregistered, %d stale" % (len(missing), len(stale)), file=sys.stderr)
        return 1
    print("identity review: %d detections, %d registered exceptions" % (len(detections), len(entries)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
