#!/usr/bin/env python3
"""Generate a pinned, local Navi33 GC11.0.2 RS64 PFP PSP-staging header.

Source: beagleboard/mirror-linux-firmware at fixed commit
2f411c10e4570d03426d3cb095471aa1120114ab,
amdgpu/gc_11_0_2_pfp.bin (reviewed Git blob SHA-1).
No proprietary binary, payload, or generated header is committed.

Usage:
    python3 tools/gen_navi33_gc_pfp_fw_header.py \
      /path/gc_11_0_2_pfp.bin RedNavi/navi33_gc_pfp_fw.h
"""
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path

# Also support loading this CLI by filename outside the checkout.
_spec = spec_from_file_location("navi33_gc_rs64", Path(__file__).with_name("navi33_gc_rs64.py"))
_rs64 = module_from_spec(_spec)
_spec.loader.exec_module(_rs64)

SOURCE_REPO = _rs64.SOURCE_REPO
SOURCE_COMMIT = _rs64.SOURCE_COMMIT
REVIEWED_GIT_BLOB_SHA1 = "4d18151728ccc513fbabddec25f58dcccc8eee2a"
REVIEWED_FILE_BYTES = 230496
MAX_STAGING_BYTES = 1 << 20

_firmware = _rs64.Firmware("PFP", REVIEWED_FILE_BYTES, MAX_STAGING_BYTES,
                           "optional PSP P0/P1 stacks")
TARGET_BASENAME = _firmware.basename
git_blob_sha1 = _rs64.git_blob_sha1
u32 = _rs64.u32
parse_image = _firmware.parse_image


def generate(source, target):
    _firmware.generate(source, target, REVIEWED_GIT_BLOB_SHA1)


def main(argv=None):
    _rs64.main(__doc__, generate, argv)


if __name__ == "__main__":
    main()
