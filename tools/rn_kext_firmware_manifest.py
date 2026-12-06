# SPDX-License-Identifier: BSD-3-Clause
"""Record the optional generated firmware headers selected for a probe build."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile
import time

from firmware_allowlist import (  # noqa: E402
    FIRMWARE_HEADER_DIGEST_ALLOWLIST,
    FIRMWARE_HEADER_REQUIRED_MARKERS,
    declared_source_digests_allowed,
)

SOURCE_DIGEST = re.compile(
    rb'^(?:#define |static const char )'
    rb'(\w+Source(?:Sha256|GitBlobSha1|Blob))(?:\[\]\s*=)?\s+"([0-9a-fA-F]+)";?\s*$',
    re.MULTILINE,
)
VERIFIED_MARKER = re.compile(
    rb'^#define\s+(RN_\w+(?:SOURCE_VERIFIED|PSP_ONLY))\s+1\s*$',
    re.MULTILINE,
)


def manifest(args):
    enabled = set(args.enabled.split())
    headers = {}
    for item in args.input:
        define, separator, filename = item.partition("=")
        if not separator or not filename or not re.fullmatch(r"RN_HAVE_\w+_FW", define) or define in headers:
            raise ValueError("invalid or duplicate firmware build define")
        path = Path(filename)
        try:
            data = path.read_bytes()
        except FileNotFoundError:
            data = None
        if (data is not None) != (define in enabled):
            raise ValueError(f"{path.name}: availability changed during the build")
        entry = {"header": path.name, "included": data is not None}
        if data is not None:
            entry["header_sha256"] = hashlib.sha256(data).hexdigest()
            declared = {
                name.decode(): digest.decode().lower()
                for name, digest in SOURCE_DIGEST.findall(data)
                if len(digest) == (64 if name.endswith(b"Sha256") else 40)
            }
            entry["declared_source_digests"] = declared
            required_marker = FIRMWARE_HEADER_REQUIRED_MARKERS.get(define)
            if required_marker is not None:
                markers = {marker.decode() for marker in VERIFIED_MARKER.findall(data)}
                if required_marker not in markers:
                    raise ValueError(
                        f"{path.name}: missing required {required_marker}=1 policy marker")
                entry["enforced_policy"] = required_marker
            if define in FIRMWARE_HEADER_DIGEST_ALLOWLIST:
                if not declared_source_digests_allowed(define, declared):
                    raise ValueError(
                        f"{path.name}: declared source identity is not in the repository allowlist")
        headers[define] = entry
    if enabled - headers.keys():
        raise ValueError("enabled firmware define without a corresponding header")
    return json.dumps({
        "schema": 1,
        "firmware_asic": args.asic,
        "rlc_autoload_compiled": args.rlc_autoload,
        "smu_mailbox_compiled": args.smu_mailbox,
        "headers": headers,
    }, indent=2, sort_keys=True) + "\n"


def wait_for_make_timestamp(paths):
    # macOS GNU Make 3.81 compares whole seconds. A changed stamp must be
    # newer than existing artifacts even when the builds run back-to-back.
    newest = 0
    for path in paths:
        try:
            newest = max(newest, path.stat().st_mtime_ns // 1_000_000_000)
        except FileNotFoundError:
            continue
    now = time.time()
    if newest > int(now):
        raise ValueError("existing build output is dated in the future; clean the build or correct the clock")
    if newest == int(now):
        time.sleep(newest + 1 - now)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--newer-than", action="append", type=Path, default=[])
    parser.add_argument("--asic", required=True)
    parser.add_argument("--enabled", required=True, help="space-separated build defines")
    parser.add_argument("--rlc-autoload", action="store_true")
    parser.add_argument("--smu-mailbox", action="store_true")
    parser.add_argument("input", nargs="+", metavar="DEFINE=HEADER")
    args = parser.parse_args()
    temp = None
    try:
        contents = manifest(args)
        try:
            current = args.output.read_text(encoding="utf-8")
        except FileNotFoundError:
            current = None
        if current == contents:
            return 0
        if args.verify:
            raise ValueError("firmware inputs changed during the build; rerun make")
        wait_for_make_timestamp(args.newer_than)
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=args.output.parent,
                                         delete=False) as output:
            temp = Path(output.name)
            output.write(contents)
            os.fchmod(output.fileno(), 0o644)
        temp.replace(args.output)
    except (OSError, ValueError) as error:
        print(f"kext firmware manifest: {error}", file=sys.stderr)
        return 1
    finally:
        if temp is not None:
            temp.unlink(missing_ok=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
