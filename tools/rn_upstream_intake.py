#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Helemen7 and RedNavi contributors
"""Validator for the upstream intake ledger (docs/architecture/upstream-intake.json).

The ledger is the reviewable record of every upstream port, dependency and
external binary input, per ADA-16.  The validator enforces the mechanical part
of the policy: required fields, pin status discipline, owned pin gaps, real
local paths, catalogue-resolvable regression tests, and evidence levels.  It
cannot judge whether a rationale is honest; that remains architecture review.

Usage:
  python3 tools/rn_upstream_intake.py [--ledger PATH]
"""

import argparse
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_LEDGER = os.path.join(ROOT, "docs", "architecture", "upstream-intake.json")
DEFAULT_CATALOGUE = os.path.join(ROOT, "tests", "catalogue", "catalogue.json")

KINDS = {"port", "dependency", "external-binary", "reference"}
PIN_STATUSES = {"pinned", "partially-pinned", "unpinned-legacy", "not-applicable"}
EVIDENCE_RE = re.compile(r"^E[0-4]\b")
ID_RE = re.compile(r"^UI-\d+$")

REQUIRED_SCALARS = (
    "id", "kind", "project", "license", "credit", "semantic_purpose",
    "minimal_repro", "applicability", "evidence", "owner", "review",
)
REQUIRED_LISTS = ("relevant_commits", "risks", "tests")


def catalogue_ids(path):
    try:
        with open(path) as f:
            return {c["id"] for c in json.load(f)["cases"]}
    except (OSError, KeyError, ValueError):
        return set()


def validate(ledger_path=DEFAULT_LEDGER, catalogue_path=DEFAULT_CATALOGUE):
    errors = []
    try:
        with open(ledger_path) as f:
            ledger = json.load(f)
    except (OSError, ValueError) as e:
        return ["ledger %s: %s" % (ledger_path, e)]

    entries = ledger.get("entries")
    if not isinstance(entries, list) or not entries:
        return ["ledger has no entries"]

    ids = catalogue_ids(catalogue_path)
    seen = set()
    for e in entries:
        eid = e.get("id", "<no id>") if isinstance(e, dict) else "<not an object>"
        if not isinstance(e, dict):
            errors.append("entry is not an object")
            continue
        for key in REQUIRED_SCALARS:
            if not isinstance(e.get(key), str) or not e[key].strip():
                errors.append("%s: missing or empty scalar field %s" % (eid, key))
        for key in REQUIRED_LISTS:
            if not isinstance(e.get(key), list) or not e[key]:
                errors.append("%s: missing or empty list field %s" % (eid, key))
        if eid in seen:
            errors.append("%s: duplicate id" % eid)
        seen.add(eid)
        if not ID_RE.match(eid):
            errors.append("%s: id must match UI-NNN" % eid)
        if e.get("kind") not in KINDS:
            errors.append("%s: kind must be one of %s" % (eid, sorted(KINDS)))

        version = e.get("version")
        if not isinstance(version, dict) or version.get("status") not in PIN_STATUSES:
            errors.append("%s: version.status must be one of %s" % (eid, sorted(PIN_STATUSES)))
        else:
            if not isinstance(version.get("value"), str) or not version["value"].strip():
                errors.append("%s: version.value must name the pin or the gap" % eid)
            if version["status"] in ("partially-pinned", "unpinned-legacy"):
                gap = e.get("pin_gap")
                if not isinstance(gap, dict) or not all(
                    isinstance(gap.get(k), str) and gap[k].strip() for k in ("owner", "risk", "remediation")
                ):
                    errors.append("%s: unpinned intake requires pin_gap with owner, risk and remediation" % eid)

        if not EVIDENCE_RE.match(e.get("evidence", "")):
            errors.append("%s: evidence must start with an evidence level E0..E4" % eid)

        for p in e.get("local_paths", []):
            if not os.path.exists(os.path.join(ROOT, p)):
                errors.append("%s: local path does not exist: %s" % (eid, p))

        for t in e.get("tests", []):
            if ids and t not in ids:
                errors.append("%s: test is not a catalogue case: %s" % (eid, t))

    order = [e.get("id", "") for e in entries if isinstance(e, dict)]
    if order != sorted(order):
        errors.append("entries must be sorted by id")
    return errors


def main(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument("--ledger", default=DEFAULT_LEDGER)
    parser.add_argument("--catalogue", default=DEFAULT_CATALOGUE)
    args = parser.parse_args(argv)
    errors = validate(args.ledger, args.catalogue)
    if errors:
        for err in errors:
            print("upstream-intake: %s" % err, file=sys.stderr)
        return 1
    with open(args.ledger) as f:
        n = len(json.load(f)["entries"])
    print("upstream-intake: %d entries valid" % n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
