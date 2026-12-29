#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Compare the staged-on-disk kexts with the official Tahoe AuxKC."""

import argparse
from pathlib import Path
import re
import subprocess
import sys


AUXKC = Path("/Library/KernelCollections/AuxiliaryKernelExtensions.kc")
EXTENSIONS = Path("/Library/Extensions")
KEXTS = ("RedNaviFB", "RedNaviAccel2")
UUID = r"[0-9a-fA-F]{8}(?:-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}"


def command_output(*argv):
    proc = subprocess.run(argv, capture_output=True, text=True, timeout=45)
    if proc.returncode != 0:
        detail = proc.stderr.strip() or proc.stdout.strip() or str(proc.returncode)
        raise ValueError(f"{argv[0]}: {detail}")
    return proc.stdout.splitlines()


def valid_uuid(match, source):
    if not match or not int(match[1].replace("-", ""), 16):
        raise ValueError(f"{source}: UUID 無效")
    return match[1].upper()


def disk_uuid(name, bundle, allow_missing):
    if not (bundle.exists() or bundle.is_symlink()):
        if allow_missing:
            return None
        raise ValueError(f"{bundle}：找不到已安裝的 kext")

    binary = bundle / "Contents" / "MacOS" / name
    lines = command_output("/usr/bin/xcrun", "dwarfdump", "--uuid", str(binary))
    rows = [line.strip() for line in lines if "(x86_64)" in line]
    if len(rows) != 1:
        raise ValueError(f"{binary}：預期恰有一個 x86_64 UUID")
    pattern = rf"UUID:\s+({UUID})\s+\(x86_64\)\s+{re.escape(str(binary))}"
    return valid_uuid(re.fullmatch(pattern, rows[0]), str(binary))


def collection_uuid(name, bundle, lines):
    identifier = re.escape(f"org.rednavi.{name}")
    rows = [line.strip() for line in lines
            if re.search(rf"(?<![\w.-]){identifier}(?![\w.-])", line)]
    if not rows:
        return None
    if len(rows) != 1:
        raise ValueError(f"AuxKC {name}：預期最多一筆 kext 資料，實際有 {len(rows)} 筆")

    match = re.fullmatch(rf"{identifier}:?\s+(?:UUID:\s*)?({UUID})", rows[0])
    if not match:
        # Tahoe can include version and installed bundle path before the UUID.
        # Accept the /Library/Extensions path only, never a staging path.
        match = re.fullmatch(
            rf"{identifier}\s+[0-9]+(?:\.[0-9]+){{2}}\s+{re.escape(str(bundle))}\s+\(({UUID})\)",
            rows[0],
        )
    return valid_uuid(match, f"AuxKC {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--allow-missing", action="store_true",
                        help="allow a kext absent on disk and from the collection")
    options = parser.parse_args()

    try:
        bundles = {name: EXTENSIONS / (name + ".kext") for name in KEXTS}
        expected = {name: disk_uuid(name, bundle, options.allow_missing)
                    for name, bundle in bundles.items()}
        if not (AUXKC.exists() or AUXKC.is_symlink()) and all(uuid is None for uuid in expected.values()):
            return 0

        lines = command_output("/usr/bin/kmutil", "inspect", "-V", "release", "--no-variant-extension",
                               "-A", str(AUXKC), "--show-kext-uuids")
        for name, bundle in bundles.items():
            actual = collection_uuid(name, bundle, lines)
            if actual != expected[name]:
                raise ValueError(f"{name}：磁碟 UUID {expected[name] or '無'}，AuxKC UUID {actual or '無'}")
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        print(f"[WARN] 無法確認正式 AuxKC：{exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
