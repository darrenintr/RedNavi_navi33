#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Commit message and DCO Signed-off-by linter for RedNavi.

Enforces the mechanical commit rules previously documented in CONTRIBUTING.md:
- Non-empty English (ASCII) subject line.
- No Conventional Commits prefixes (feat:, fix:, fix(scope):, chore:, etc.).
- Every non-merge commit carries a Signed-off-by: Name <email> trailer.
- Optional --no-merge check rejects merge commits in a PR range.

Usage:
  python3 tools/rn_commit_lint.py --stdin
  python3 tools/rn_commit_lint.py --message-file COMMIT_EDITMSG
  python3 tools/rn_commit_lint.py --range BASE..HEAD [--no-merge]
"""

import argparse
import re
import subprocess
import sys

CONVENTIONAL_PREFIX_RE = re.compile(
    r"^(feat|fix|chore|docs|refactor|test|tests|ci|build|perf|style|revert)"
    r"(\([^)]+\))?!?\s*:",
    re.IGNORECASE,
)
SIGNED_OFF_BY_RE = re.compile(r"^Signed-off-by:\s+\S.+\s+<[^<>\s]+@[^<>\s]+>\s*$", re.MULTILINE)
CJK_RE = re.compile(r"[\u3000-\u9fff\uf900-\ufaff\uff00-\uffef]")


def validate_message(message, label="commit"):
    errors = []
    lines = [l for l in message.splitlines() if not l.startswith("#")]
    non_empty = [l.strip() for l in lines if l.strip()]
    if not non_empty:
        return ["%s: empty commit message" % label]

    subject = non_empty[0]
    if CONVENTIONAL_PREFIX_RE.match(subject):
        errors.append(
            "%s: Conventional Commit prefix not allowed (%r); use 'Area: plain English sentence'"
            % (label, subject)
        )
    if CJK_RE.search(message):
        errors.append("%s: commit message must be written in English" % label)
    if not SIGNED_OFF_BY_RE.search("\n".join(lines)):
        errors.append("%s: missing 'Signed-off-by: Name <email>' trailer (use git commit -s)" % label)
    return errors


def validate_range(rev_range, root=".", no_merge=False):
    res = subprocess.run(
        ["git", "-C", root, "rev-list", rev_range],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode != 0:
        return ["git rev-list %s failed: %s" % (rev_range, res.stderr.strip())], 0

    shas = [s.strip() for s in res.stdout.splitlines() if s.strip()]
    errors = []
    for sha in shas:
        short = sha[:12]
        parents = subprocess.check_output(
            ["git", "-C", root, "show", "-s", "--format=%P", sha], text=True
        ).split()
        if len(parents) > 1:
            if no_merge:
                errors.append("%s: merge commit not allowed; rebase on main" % short)
            continue
        msg = subprocess.check_output(
            ["git", "-C", root, "show", "-s", "--format=%B", sha], text=True
        )
        errors.extend(validate_message(msg, label=short))
    return errors, len(shas)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--stdin", action="store_true", help="Read a commit message from stdin")
    group.add_argument("--message-file", help="Path to a commit message file")
    group.add_argument("--range", metavar="BASE..HEAD", help="Validate every commit in a Git range")
    parser.add_argument("--root", default=".", help="Git repository root for --range")
    parser.add_argument("--no-merge", action="store_true", help="Reject merge commits in --range")
    args = parser.parse_args(argv)

    if args.stdin:
        errors = validate_message(sys.stdin.read(), label="stdin")
        count = 1
    elif args.message_file:
        with open(args.message_file, encoding="utf-8") as fp:
            errors = validate_message(fp.read(), label=args.message_file)
        count = 1
    else:
        errors, count = validate_range(args.range, root=args.root, no_merge=args.no_merge)

    if errors:
        for err in errors:
            print("rn-commit-lint: %s" % err, file=sys.stderr)
        return 1
    print("rn-commit-lint: OK (%d commit(s) validated)" % count)
    return 0


if __name__ == "__main__":
    sys.exit(main())
