# SPDX-License-Identifier: BSD-3-Clause
"""Validate the evidence fields in a RedNavi pull-request description."""

import argparse
import json
from pathlib import Path
import re
import sys

LANES = {
    "E0": ("source-review",),
    "E1": ("host", "metal-host"),
    "E2": ("software-vulkan",),
    "E3": ("hardware-offscreen",),
    "E4": ("hardware-integration",),
}
REQUIRED = ("Level", "Lane", "Revision", "Tests", "Results", "Gaps")
HARDWARE = ("Bench", "Artifact SHA-256")


def visible_lines(body):
    fence = ""
    in_comment = False
    for line in body.splitlines():
        delimiter = re.match(r"^ {0,3}(`{3,}|~{3,})(.*)$", line)
        if fence:
            if delimiter and delimiter[1].startswith(fence) and not delimiter[2].strip():
                fence = ""
            continue
        if delimiter and not in_comment:
            fence = delimiter[1]
            continue
        visible = ""
        while line:
            if in_comment:
                _, end, line = line.partition("-->")
                in_comment = not end
            else:
                text, start, line = line.partition("<!--")
                visible += text
                in_comment = bool(start)
        yield visible


def validate(body):
    fields, errors = {}, []
    sections = 0
    in_evidence = False
    for line in visible_lines(body):
        heading = re.match(r"^ {0,3}(#{1,2})[ \t]+(.+?)\s*$", line)
        if heading:
            in_evidence = heading.groups() == ("##", "Evidence")
            if in_evidence:
                sections += 1
            continue
        if not in_evidence:
            continue
        field = re.match(r"^[-*][ \t]+([^:]+):[ \t]*(.*)$", line)
        if not field or field[1] not in REQUIRED + HARDWARE:
            continue
        name, value = field.groups()
        if name in fields:
            errors.append(f"Evidence field {name} must appear once")
        value = value.strip()
        if value.startswith("`") and value.endswith("`"):
            value = value[1:-1].strip()
        fields[name] = value

    if sections != 1:
        return ["Provide exactly one '## Evidence' section"]
    level = fields.get("Level")
    required = REQUIRED + HARDWARE if level in ("E3", "E4") else REQUIRED
    for name in required:
        if not fields.get(name):
            errors.append(f"Evidence field {name} is required")
    if level and level not in LANES:
        errors.append("Evidence level must be E0, E1, E2, E3 or E4")
    if level in LANES and fields.get("Lane") and fields["Lane"] not in LANES[level]:
        errors.append(f"{level} evidence requires lane {' or '.join(LANES[level])}")
    if fields.get("Revision") and not re.fullmatch(r"[0-9a-fA-F]{7,40}", fields["Revision"]):
        errors.append("Evidence Revision must be a Git commit hash (7 to 40 hex digits)")
    if fields.get("Artifact SHA-256") and not re.fullmatch(r"[0-9a-fA-F]{64}", fields["Artifact SHA-256"]):
        errors.append("Evidence Artifact SHA-256 must be a 64-digit hex digest")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--event", type=Path, help="GitHub pull_request event JSON (default: read a PR description from stdin)")
    args = parser.parse_args()
    try:
        if args.event:
            event = json.loads(args.event.read_text(encoding="utf-8"))
            body = event["pull_request"]["body"]
            if body is None:
                body = ""
            if not isinstance(body, str):
                raise ValueError
        else:
            body = sys.stdin.read()
    except (OSError, ValueError, TypeError, KeyError):
        print("pr-evidence: could not read a pull-request description", file=sys.stderr)
        return 1

    errors = validate(body)
    for error in errors:
        print(f"pr-evidence: {error}", file=sys.stderr)
    if errors:
        return 1
    print("pr-evidence: required evidence metadata is present")
    return 0


if __name__ == "__main__":
    sys.exit(main())
