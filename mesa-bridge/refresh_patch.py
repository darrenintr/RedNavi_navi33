#!/usr/bin/env python3
"""Refresh the RedNavi copies in the Mesa patch, or verify them with --check.

An optional patched Mesa checkout supplies the Mesa-specific files under
src/amd/common/apple/. The RedNavi bridge and wire header always come from
this repository. Hunks that edit existing Mesa files are left as-is.
"""

import argparse
from pathlib import Path
import re
import sys

BRIDGE = Path(__file__).resolve().parent
PATCH = BRIDGE / "patches/0001-radv-darwin-iokit.patch"
APPLE = "src/amd/common/apple/"
SOURCES = {
    "ac_apple_iokit.c": BRIDGE / "src/ac_apple_iokit.c",
    "rn_uapi.h": BRIDGE.parent / "RedNavi/rn_uapi.h",
}
FULL_FILE_HUNK = re.compile(r"^@@ -0,0 \+1,\d+ @@\n(?:\+[^\n]*\n)+\Z", re.MULTILINE)

# Mesa's ac_gpu_info.h requires these two entry points and its radeon_info type.
MESA_GPU_INFO = """int ac_drm_query_pci_bus_info(ac_drm_device *dev, struct radeon_info *info)
{
   uint16_t domain = 0;
   uint8_t bus = 0, device = 0, function = 0;
   ac_apple_pci_bus_info(dev, &domain, &bus, &device, &function);
   info->pci.domain = domain;
   info->pci.bus = bus;
   info->pci.dev = device;
   info->pci.func = function;
   return 0;
}

void ac_drm_query_has_vm_always_valid(ac_drm_device *dev, struct radeon_info *info)
{
   (void)dev;
   info->has_vm_always_valid = true;
}
"""


def bridge_for_mesa(source):
    include = '#include "ac_apple_iokit.h"\n'
    definitions = "\nstatic struct ac_drm_device *last_dev"
    if source.count(include) != 1 or source.count(definitions) != 1:
        raise ValueError("cannot place the Mesa GPU-info glue in ac_apple_iokit.c")
    source = source.replace(include, include + '#include "ac_gpu_info.h"\n')
    return source.replace(definitions, "\n\n" + MESA_GPU_INFO + definitions)


def refresh(patch, tree=None):
    blocks = re.split(r"(?=^diff --git )", patch, flags=re.MULTILINE)
    seen = set()
    changed = []
    for index, block in enumerate(blocks):
        header = block.partition("\n")[0]
        _, _, name = header.partition(f" b/{APPLE}")
        if not name:
            continue

        source = SOURCES.get(name)
        if source:
            if name in seen:
                raise ValueError(f"duplicate patch block for {APPLE}{name}")
            seen.add(name)
        elif tree is not None and (tree / APPLE / name).is_file():
            source = tree / APPLE / name
        else:
            continue

        hunk = FULL_FILE_HUNK.search(block)
        if hunk is None:
            raise ValueError(f"expected a single full-file addition for {APPLE}{name}")
        contents = source.read_text(encoding="utf-8")
        if name == "ac_apple_iokit.c":
            contents = bridge_for_mesa(contents)
        if not contents.endswith("\n"):
            raise ValueError(f"expected a trailing newline in {source}")
        lines = contents.splitlines(keepends=True)
        replacement = f"@@ -0,0 +1,{len(lines)} @@\n" + "".join("+" + line for line in lines)
        if replacement != hunk.group():
            changed.append(name)
            blocks[index] = block[:hunk.start()] + replacement

    missing = SOURCES.keys() - seen
    if missing:
        raise ValueError("missing patch blocks for " + ", ".join(sorted(missing)))
    return "".join(blocks), changed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="report stale copies without writing")
    parser.add_argument("tree", nargs="?", type=Path, help="optional patched Mesa checkout")
    args = parser.parse_args()
    if args.tree is not None and not (args.tree / APPLE).is_dir():
        parser.error(f"{args.tree} has no patched {APPLE} directory")
    try:
        patch, changed = refresh(PATCH.read_text(encoding="utf-8"), args.tree)
        if args.check and changed:
            print("Stale Mesa patch copies: " + ", ".join(changed), file=sys.stderr)
            print("Run python3 mesa-bridge/refresh_patch.py to update the RedNavi copies.", file=sys.stderr)
            return 1
        if changed:
            PATCH.write_text(patch, encoding="utf-8")
            print("Refreshed Mesa patch copies: " + ", ".join(changed))
        else:
            print("Mesa patch copies are current")
    except (OSError, ValueError) as error:
        print(error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
