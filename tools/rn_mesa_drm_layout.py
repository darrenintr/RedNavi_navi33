# SPDX-License-Identifier: BSD-3-Clause
"""Check the kext's AMDGPU DRM subset against a Mesa source tree with Clang."""

import argparse
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
RECORD = re.compile(
    r"^\s*0 \| struct (drm_amdgpu_\w+)\n(.*?\[sizeof=\d+, align=\d+\])",
    re.MULTILINE | re.DOTALL,
)
CONSTANT = re.compile(r"^#define (AMDGPU_\w+) (.+)$", re.MULTILINE)
INTEGER = re.compile(r"\b(u?)int(8|16|32|64)_t\b")


def declarations(clang, header):
    command = [clang, "-x", "c", str(header)]
    record_dump = subprocess.check_output(
        command + ["-fsyntax-only", "-Xclang", "-fdump-record-layouts-complete"], text=True
    )
    records = {}
    for name, layout in RECORD.findall(record_dump):
        # Clang includes source locations in names of anonymous union members.
        layout = re.sub(r" at [^\n]*?:\d+:\d+", "", layout)
        records[name] = INTEGER.sub(lambda match: f"__{'u' if match[1] else 's'}{match[2]}", layout)
    macro_dump = subprocess.check_output(command + ["-dM", "-E"], text=True)
    constants = {name: "".join(value.split()).lower() for name, value in CONSTANT.findall(macro_dump)}
    if not records or not constants:
        raise ValueError(f"no AMDGPU DRM declarations found in {header}")
    return records, constants


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mesa_tree", type=Path)
    parser.add_argument("--clang", default="clang")
    args = parser.parse_args()
    try:
        local = declarations(args.clang, ROOT / "RedNavi/rn_drm_uapi.h")
        mesa = declarations(args.clang, args.mesa_tree / "include/drm-uapi/amdgpu_drm.h")
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(error, file=sys.stderr)
        return 1

    mismatch = False
    for kind, our_values, mesa_values in zip(("record layout", "constant"), local, mesa):
        for name, value in our_values.items():
            if mesa_values.get(name) != value:
                print(f"{name}: missing or different Mesa {kind}", file=sys.stderr)
                mismatch = True
    if mismatch:
        return 1
    print(f"Mesa DRM subset matches: {len(local[0])} record layouts, {len(local[1])} constants")
    return 0


if __name__ == "__main__":
    sys.exit(main())
